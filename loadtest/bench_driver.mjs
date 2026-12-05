#!/usr/bin/env node
/**
 * PayStream Windows-Native Open-Model Benchmark Driver
 *
 * Implements a `constant-arrival-rate` open-model load generator using Node 22 `fetch`,
 * preventing coordinated omission by dispatching requests on a fixed wall-clock schedule
 * independent of downstream response latency.
 *
 * Workload mix (70 / 25 / 5):
 *   - 70% GET /v1/payments/{id}
 *   - 25% GET /v1/payments?status=CAPTURED&limit=50 (or optional core OFFSET 5000 comparison)
 *   -  5% POST /v1/payments (tok_approve)
 *
 * Also captures PostgreSQL `EXPLAIN (ANALYZE, BUFFERS)` query plans via `psql.exe`.
 */

import { execFileSync } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

const MERCHANT_1_ID = '01900000-0000-7000-8000-000000000001';
const BENCH_API_KEY = process.env.BENCH_API_KEY ?? 'sk_test_bench_secret_benchmark_key_01';

function parseArgs(argv) {
  const opts = {
    step: process.env.BENCH_STEP ?? 'ad_hoc',
    rate: Number(process.env.BENCH_RATE ?? 150),
    warmupSec: Number(process.env.BENCH_WARMUP_SEC ?? 10),
    durationSec: Number(process.env.BENCH_DURATION_SEC ?? 30),
    gatewayUrl: (process.env.GATEWAY_URL ?? 'http://127.0.0.1:3000').replace(/\/+$/, ''),
    coreUrl: (process.env.CORE_URL ?? 'http://127.0.0.1:8080').replace(/\/+$/, ''),
    simulatorUrl: (process.env.SIMULATOR_URL ?? 'http://127.0.0.1:4001').replace(/\/+$/, ''),
    databaseUrl:
      process.env.DATABASE_URL ?? 'postgresql://paystream:paystream@127.0.0.1:5432/paystream',
    outDir: process.env.BENCH_OUT_DIR ?? path.resolve('loadtest/results'),
    captureExplain: process.env.BENCH_CAPTURE_EXPLAIN !== 'false',
    listTarget: process.env.BENCH_LIST_TARGET ?? 'gateway', // 'gateway' | 'core_offset' | 'core_keyset'
    microList: process.env.BENCH_MICRO_LIST ?? '', // '' | 'offset' | 'keyset'
    microRate: Number(process.env.BENCH_MICRO_RATE ?? 25),
    listOffset: Number(process.env.BENCH_LIST_OFFSET ?? 5000),
    samplePoolSize: Number(process.env.BENCH_SAMPLE_POOL_SIZE ?? 200),
    maxInFlight: Number(process.env.BENCH_MAX_IN_FLIGHT ?? 1500),
    requestTimeoutMs: Number(process.env.BENCH_REQUEST_TIMEOUT_MS ?? 10_000),
    skipMicro: process.env.BENCH_SKIP_MICRO === 'true',
  };

  for (let i = 0; i < argv.length; i += 1) {
    const a = argv[i];
    const next = () => argv[++i];
    if (a === '--step') opts.step = next();
    else if (a === '--rate') opts.rate = Number(next());
    else if (a === '--warmup-sec') opts.warmupSec = Number(next());
    else if (a === '--duration-sec') opts.durationSec = Number(next());
    else if (a === '--gateway-url') opts.gatewayUrl = next().replace(/\/+$/, '');
    else if (a === '--core-url') opts.coreUrl = next().replace(/\/+$/, '');
    else if (a === '--simulator-url') opts.simulatorUrl = next().replace(/\/+$/, '');
    else if (a === '--database-url') opts.databaseUrl = next();
    else if (a === '--out-dir') opts.outDir = path.resolve(next());
    else if (a === '--list-target') opts.listTarget = next();
    else if (a === '--micro-list') opts.microList = next();
    else if (a === '--micro-rate') opts.microRate = Number(next());
    else if (a === '--list-offset') opts.listOffset = Number(next());
    else if (a === '--sample-pool-size') opts.samplePoolSize = Number(next());
    else if (a === '--no-explain') opts.captureExplain = false;
    else if (a === '--skip-micro') opts.skipMicro = true;
  }
  return opts;
}

function resolvePsqlBinary() {
  if (process.env.PSQL_PATH && fs.existsSync(process.env.PSQL_PATH)) {
    return process.env.PSQL_PATH;
  }
  const winDefault = 'C:\\Program Files\\PostgreSQL\\17\\bin\\psql.exe';
  if (fs.existsSync(winDefault)) {
    return winDefault;
  }
  return 'psql';
}

const PSQL_BIN = resolvePsqlBinary();

function runPsql(databaseUrl, sql) {
  return execFileSync(PSQL_BIN, [databaseUrl, '-v', 'ON_ERROR_STOP=1', '-X', '-q', '-c', sql], {
    encoding: 'utf8',
    maxBuffer: 16 * 1024 * 1024,
  });
}

function queryPsqlScalarLines(databaseUrl, sql) {
  const out = execFileSync(
    PSQL_BIN,
    [databaseUrl, '-v', 'ON_ERROR_STOP=1', '-X', '-q', '-t', '-A', '-F', '|', '-c', sql],
    { encoding: 'utf8', maxBuffer: 16 * 1024 * 1024 }
  );
  return out
    .split(/\r?\n/)
    .map((l) => l.trim())
    .filter(Boolean)
    .map((l) => l.split('|'));
}

function percentile(sorted, p) {
  if (sorted.length === 0) return 0;
  const idx = Math.min(sorted.length - 1, Math.max(0, Math.ceil((p / 100) * sorted.length) - 1));
  return Number(sorted[idx].toFixed(3));
}

function summarizeLatencies(values) {
  if (values.length === 0) {
    return { count: 0, mean_ms: 0, p50_ms: 0, p95_ms: 0, p99_ms: 0, min_ms: 0, max_ms: 0 };
  }
  const sorted = [...values].sort((a, b) => a - b);
  let sum = 0;
  for (const v of sorted) sum += v;
  return {
    count: sorted.length,
    mean_ms: Number((sum / sorted.length).toFixed(3)),
    p50_ms: percentile(sorted, 50),
    p95_ms: percentile(sorted, 95),
    p99_ms: percentile(sorted, 99),
    min_ms: Number(sorted[0].toFixed(3)),
    max_ms: Number(sorted[sorted.length - 1].toFixed(3)),
  };
}

function sleep(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

async function fetchJson(url, options = {}) {
  const res = await fetch(url, options);
  const text = await res.text();
  let json = null;
  try {
    json = text ? JSON.parse(text) : null;
  } catch {
    json = null;
  }
  return { status: res.status, headers: res.headers, json, text };
}

async function loadFixtures(opts) {
  const rows = queryPsqlScalarLines(
    opts.databaseUrl,
    `
    SELECT id::text,
           to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD"T"HH24:MI:SS.US"Z"')
    FROM payments
    WHERE merchant_id = '${MERCHANT_1_ID}'::uuid
      AND status = 'CAPTURED'
    ORDER BY created_at DESC, id DESC
    LIMIT ${Math.max(5050, opts.samplePoolSize)};
    `
  );
  if (rows.length === 0) {
    throw new Error('No CAPTURED payments found for Merchant 1. Run loadtest/seed.sql first.');
  }

  // Sample IDs evenly from top 5,000 rows so GET /v1/payments/{id} exercises hot working set
  const samplePool = [];
  const step = Math.max(1, Math.floor(Math.min(rows.length, 5000) / opts.samplePoolSize));
  for (let i = 0; i < rows.length && samplePool.length < opts.samplePoolSize; i += step) {
    samplePool.push({ id: rows[i][0], created_at: rows[i][1] });
  }

  // Pick a cursor at row ~5000 (or last available) so keyset cursor query aligns with OFFSET 5000
  const cursorRow = rows[Math.min(rows.length - 1, Math.max(0, opts.listOffset - 1))];
  const cursorObj = { c: cursorRow[1], i: cursorRow[0] };
  const cursorToken = Buffer.from(JSON.stringify(cursorObj), 'utf8').toString('base64url');

  return {
    sampleIds: samplePool.map((r) => r.id),
    sampleId: samplePool[0].id,
    cursorRow,
    cursorToken,
  };
}

function captureExplainPlans(opts, fixtures) {
  const paymentCols =
    "id::text, merchant_id::text, order_reference, amount_minor, captured_minor, refunded_minor, " +
    "currency, capture_method, status, acquirer_ref, failure_code, failure_message, " +
    "metadata::text, version, " +
    "to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'), " +
    "to_char(updated_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')";

  const listCols =
    "p.id::text, p.merchant_id::text, p.order_reference, p.amount_minor, p.captured_minor, p.refunded_minor, " +
    "p.currency, p.capture_method, p.status, p.acquirer_ref, NULL::text, NULL::text, " +
    "'{}'::text, p.version, " +
    "to_char(p.created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'), " +
    "to_char(p.updated_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')";

  const plans = {};

  plans.list_offset_5000 = runPsql(
    opts.databaseUrl,
    `EXPLAIN (ANALYZE, BUFFERS)
     SELECT ${listCols}
     FROM payments p
     WHERE p.merchant_id = '${MERCHANT_1_ID}'::uuid
       AND p.status = 'CAPTURED'
     ORDER BY p.created_at DESC, p.id DESC
     LIMIT 51 OFFSET ${opts.listOffset};`
  );

  plans.list_keyset_cursor_at_5000 = runPsql(
    opts.databaseUrl,
    `EXPLAIN (ANALYZE, BUFFERS)
     SELECT ${listCols}
     FROM payments p
     WHERE p.merchant_id = '${MERCHANT_1_ID}'::uuid
       AND p.status = 'CAPTURED'
       AND (p.created_at, p.id) < ('${fixtures.cursorRow[1]}'::timestamptz, '${fixtures.cursorRow[0]}'::uuid)
     ORDER BY p.created_at DESC, p.id DESC
     LIMIT 51;`
  );

  plans.list_keyset_page1 = runPsql(
    opts.databaseUrl,
    `EXPLAIN (ANALYZE, BUFFERS)
     SELECT ${listCols}
     FROM payments p
     WHERE p.merchant_id = '${MERCHANT_1_ID}'::uuid
       AND p.status = 'CAPTURED'
     ORDER BY p.created_at DESC, p.id DESC
     LIMIT 51;`
  );

  plans.get_payment_by_id = runPsql(
    opts.databaseUrl,
    `EXPLAIN (ANALYZE, BUFFERS)
     SELECT ${paymentCols}
     FROM payments
     WHERE id = '${fixtures.sampleId}'::uuid
       AND merchant_id = '${MERCHANT_1_ID}'::uuid;`
  );

  return plans;
}

async function runOpenModelPhase(opts, fixtures, phaseName, rate, durationSec, listTarget) {
  const totalRequests = Math.max(1, Math.round(rate * durationSec));
  const intervalMs = 1000 / rate;

  const allLatencies = [];
  const byOp = {
    get_payment: [],
    list_payments: [],
    create_payment: [],
  };
  const statusCounts = {};
  let errorCount = 0;
  let droppedOverload = 0;
  let cacheHits = 0;
  let cacheMisses = 0;
  let inFlight = 0;

  const runPrefix = `${opts.step}_${phaseName}_${Date.now().toString(36)}`;
  const startWall = performance.now();
  const pending = new Set();

  const dispatchOne = (seq) => {
    if (inFlight >= opts.maxInFlight) {
      droppedOverload += 1;
      errorCount += 1;
      return;
    }

    const r = seq % 20; // exact 70% / 25% / 5% deterministic mix (14 / 5 / 1)
    let op;
    let url;
    let fetchOpts;

    if (r < 14) {
      op = 'get_payment';
      const id = fixtures.sampleIds[seq % fixtures.sampleIds.length];
      url = `${opts.gatewayUrl}/v1/payments/${id}`;
      fetchOpts = {
        method: 'GET',
        headers: { Authorization: `Bearer ${BENCH_API_KEY}` },
        signal: AbortSignal.timeout(opts.requestTimeoutMs),
      };
    } else if (r < 19) {
      op = 'list_payments';
      if (listTarget === 'core_offset') {
        url = `${opts.coreUrl}/internal/v1/payments?status=CAPTURED&limit=50&offset=${opts.listOffset}`;
        fetchOpts = {
          method: 'GET',
          headers: {
            'X-Merchant-Id': MERCHANT_1_ID,
            'X-Request-Id': `bench-off-${seq}`,
          },
          signal: AbortSignal.timeout(opts.requestTimeoutMs),
        };
      } else if (listTarget === 'core_keyset') {
        url = `${opts.coreUrl}/internal/v1/payments?status=CAPTURED&limit=50&cursor=${encodeURIComponent(
          fixtures.cursorToken
        )}`;
        fetchOpts = {
          method: 'GET',
          headers: {
            'X-Merchant-Id': MERCHANT_1_ID,
            'X-Request-Id': `bench-key-${seq}`,
          },
          signal: AbortSignal.timeout(opts.requestTimeoutMs),
        };
      } else {
        url = `${opts.gatewayUrl}/v1/payments?status=CAPTURED&limit=50`;
        fetchOpts = {
          method: 'GET',
          headers: { Authorization: `Bearer ${BENCH_API_KEY}` },
          signal: AbortSignal.timeout(opts.requestTimeoutMs),
        };
      }
    } else {
      op = 'create_payment';
      url = `${opts.gatewayUrl}/v1/payments`;
      fetchOpts = {
        method: 'POST',
        headers: {
          Authorization: `Bearer ${BENCH_API_KEY}`,
          'Content-Type': 'application/json',
          'Idempotency-Key': `bench-${runPrefix}-${seq}`,
        },
        body: JSON.stringify({
          order_reference: `bench_live_${runPrefix}_${seq}`,
          amount_minor: 10000,
          currency: 'INR',
          capture_method: 'MANUAL',
          payment_token: 'tok_approve',
        }),
        signal: AbortSignal.timeout(opts.requestTimeoutMs),
      };
    }

    inFlight += 1;
    const reqStart = performance.now();
    const p = fetch(url, fetchOpts)
      .then(async (res) => {
        await res.arrayBuffer();
        const elapsedMs = performance.now() - reqStart;
        allLatencies.push(elapsedMs);
        byOp[op].push(elapsedMs);

        const stKey = String(res.status);
        statusCounts[stKey] = (statusCounts[stKey] ?? 0) + 1;

        if (res.status < 200 || res.status >= 300) {
          errorCount += 1;
        }
        if (op === 'get_payment') {
          const xCache = res.headers.get('x-cache');
          if (xCache === 'HIT') cacheHits += 1;
          else if (xCache === 'MISS') cacheMisses += 1;
        }
      })
      .catch((err) => {
        const elapsedMs = performance.now() - reqStart;
        allLatencies.push(elapsedMs);
        byOp[op].push(elapsedMs);
        const errKey = err?.name === 'TimeoutError' ? 'timeout' : 'network_error';
        statusCounts[errKey] = (statusCounts[errKey] ?? 0) + 1;
        errorCount += 1;
      })
      .finally(() => {
        inFlight -= 1;
        pending.delete(p);
      });

    pending.add(p);
  };

  let sent = 0;
  while (sent < totalRequests) {
    const now = performance.now();
    const dueCount = Math.min(totalRequests, Math.floor((now - startWall) / intervalMs) + 1);
    while (sent < dueCount) {
      dispatchOne(sent);
      sent += 1;
    }
    if (sent < totalRequests) {
      const nextDueMs = startWall + sent * intervalMs;
      const waitMs = Math.max(1, Math.min(10, nextDueMs - performance.now()));
      await sleep(waitMs);
    }
  }

  await Promise.allSettled([...pending]);
  const totalElapsedSec = (performance.now() - startWall) / 1000;
  const totalGet = cacheHits + cacheMisses;

  return {
    phase: phaseName,
    target_rps: rate,
    achieved_rps: Number((sent / totalElapsedSec).toFixed(2)),
    duration_sec: Number(totalElapsedSec.toFixed(2)),
    total_requests: sent,
    dropped_overload: droppedOverload,
    error_count: errorCount,
    error_pct: Number(((errorCount / Math.max(1, sent)) * 100).toFixed(3)),
    cache_hits: cacheHits,
    cache_misses: cacheMisses,
    cache_hit_pct: totalGet > 0 ? Number(((cacheHits / totalGet) * 100).toFixed(2)) : 0,
    status_counts: statusCounts,
    overall: summarizeLatencies(allLatencies),
    by_operation: {
      get_payment: summarizeLatencies(byOp.get_payment),
      list_payments: summarizeLatencies(byOp.list_payments),
      create_payment: summarizeLatencies(byOp.create_payment),
    },
  };
}

async function runListMicroBenchmark(opts, fixtures, mode) {
  // Open-model micro-benchmark directly testing list endpoint (OFFSET 5000 vs Keyset at 5000)
  const rate = opts.microRate;
  const durationSec = 10;
  const totalRequests = rate * durationSec;
  const intervalMs = 1000 / rate;
  const latencies = [];
  let errors = 0;
  const pending = new Set();
  const startWall = performance.now();

  const url =
    mode === 'offset'
      ? `${opts.coreUrl}/internal/v1/payments?status=CAPTURED&limit=50&offset=${opts.listOffset}`
      : `${opts.coreUrl}/internal/v1/payments?status=CAPTURED&limit=50&cursor=${encodeURIComponent(
          fixtures.cursorToken
        )}`;

  let sent = 0;
  while (sent < totalRequests) {
    const now = performance.now();
    const dueCount = Math.min(totalRequests, Math.floor((now - startWall) / intervalMs) + 1);
    while (sent < dueCount) {
      const seq = sent;
      const t0 = performance.now();
      const p = fetch(url, {
        method: 'GET',
        headers: {
          'X-Merchant-Id': MERCHANT_1_ID,
          'X-Request-Id': `micro-${mode}-${seq}`,
        },
        signal: AbortSignal.timeout(opts.requestTimeoutMs),
      })
        .then(async (res) => {
          await res.arrayBuffer();
          latencies.push(performance.now() - t0);
          if (res.status !== 200) errors += 1;
        })
        .catch(() => {
          latencies.push(performance.now() - t0);
          errors += 1;
        })
        .finally(() => pending.delete(p));
      pending.add(p);
      sent += 1;
    }
    if (sent < totalRequests) {
      await sleep(2);
    }
  }
  await Promise.allSettled([...pending]);
  const elapsedSec = (performance.now() - startWall) / 1000;
  return {
    mode,
    target_rps: rate,
    achieved_rps: Number((sent / elapsedSec).toFixed(2)),
    error_pct: Number(((errors / sent) * 100).toFixed(3)),
    ...summarizeLatencies(latencies),
  };
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  fs.mkdirSync(opts.outDir, { recursive: true });

  console.log(`[bench] step=${opts.step} rate=${opts.rate} rps warmup=${opts.warmupSec}s duration=${opts.durationSec}s listTarget=${opts.listTarget}`);

  // Verify health before running
  const gwReady = await fetchJson(`${opts.gatewayUrl}/readyz`);
  if (gwReady.status !== 200) {
    throw new Error(`Gateway /readyz returned ${gwReady.status}: ${gwReady.text}`);
  }
  const simReady = await fetchJson(`${opts.simulatorUrl}/readyz`).catch(() => ({ status: 0 }));
  console.log(`[bench] gateway=/readyz 200 (redis=${gwReady.json?.redis ?? 'unknown'}) sim=${simReady.status}`);

  const fixtures = await loadFixtures(opts);
  console.log(`[bench] loaded ${fixtures.sampleIds.length} sample payment IDs; cursor row created_at=${fixtures.cursorRow[1]}`);

  let explainPlans = null;
  if (opts.captureExplain) {
    console.log('[bench] capturing PostgreSQL EXPLAIN (ANALYZE, BUFFERS) plans...');
    explainPlans = captureExplainPlans(opts, fixtures);
    const explainPath = path.join(opts.outDir, `${opts.step}_explain.txt`);
    const formatted = Object.entries(explainPlans)
      .map(([name, text]) => `=== ${name} ===\n${text.trim()}\n`)
      .join('\n');
    fs.writeFileSync(explainPath, formatted, 'utf8');
    console.log(`[bench] saved EXPLAIN plans -> ${explainPath}`);
  }

  let warmupResult = null;
  if (opts.warmupSec > 0) {
    console.log(`[bench] running warmup (${opts.warmupSec}s @ ${opts.rate} rps)...`);
    warmupResult = await runOpenModelPhase(opts, fixtures, 'warmup', opts.rate, opts.warmupSec, opts.listTarget);
    console.log(
      `[bench] warmup done: achieved=${warmupResult.achieved_rps} rps p50=${warmupResult.overall.p50_ms}ms p95=${warmupResult.overall.p95_ms}ms p99=${warmupResult.overall.p99_ms}ms err=${warmupResult.error_pct}% cache_hit=${warmupResult.cache_hit_pct}%`
    );
  }

  console.log(`[bench] running measurement (${opts.durationSec}s @ ${opts.rate} rps)...`);
  const measureResult = await runOpenModelPhase(opts, fixtures, 'measure', opts.rate, opts.durationSec, opts.listTarget);
  console.log(
    `[bench] measure done: achieved=${measureResult.achieved_rps} rps p50=${measureResult.overall.p50_ms}ms p95=${measureResult.overall.p95_ms}ms p99=${measureResult.overall.p99_ms}ms err=${measureResult.error_pct}% cache_hit=${measureResult.cache_hit_pct}%`
  );

  let microList = null;
  const effectiveMicro =
    opts.microList ||
    (opts.listTarget === 'core_offset' ? 'offset' : opts.listTarget === 'core_keyset' ? 'keyset' : '');
  if (!opts.skipMicro && (effectiveMicro === 'offset' || effectiveMicro === 'keyset')) {
    console.log('[bench] draining 5s before list micro-benchmark...');
    await sleep(5000);
    console.log(`[bench] running list micro-benchmark (mode=${effectiveMicro}, ${opts.microRate} rps, 10s)...`);
    microList = await runListMicroBenchmark(opts, fixtures, effectiveMicro);
    console.log(
      `[bench] list micro (${effectiveMicro}): p50=${microList.p50_ms}ms p95=${microList.p95_ms}ms p99=${microList.p99_ms}ms err=${microList.error_pct}%`
    );
  }

  const summary = {
    timestamp_utc: new Date().toISOString(),
    step: opts.step,
    config: {
      rate_rps: opts.rate,
      warmup_sec: opts.warmupSec,
      duration_sec: opts.durationSec,
      list_target: opts.listTarget,
      list_offset: opts.listOffset,
      sample_pool_size: fixtures.sampleIds.length,
      redis_mode: gwReady.json?.redis ?? 'unknown',
    },
    warmup: warmupResult,
    measurement: measureResult,
    list_micro: microList,
  };

  const outPath = path.join(opts.outDir, `${opts.step}_summary.json`);
  fs.writeFileSync(outPath, JSON.stringify(summary, null, 2), 'utf8');
  console.log(`[bench] saved summary -> ${outPath}`);

  if (measureResult.error_pct > 5) {
    console.warn(`[bench] WARNING: error_pct=${measureResult.error_pct}% exceeded 5%`);
  }
}

await main();
