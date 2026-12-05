#!/usr/bin/env node
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';

const CONFIG = {
  gatewayUrl: (process.env.GATEWAY_URL ?? 'http://127.0.0.1:3000').replace(/\/+$/, ''),
  coreApiUrl: (process.env.CORE_API_URL ?? 'http://127.0.0.1:8080').replace(/\/+$/, ''),
  coreWorkerUrl: (process.env.CORE_WORKER_URL ?? 'http://127.0.0.1:8081').replace(/\/+$/, ''),
  simulatorUrl: (process.env.SIMULATOR_URL ?? 'http://127.0.0.1:4001').replace(/\/+$/, ''),
  databaseUrl:
    process.env.DATABASE_URL ?? 'postgresql://paystream:paystream@127.0.0.1:5432/paystream',
  alphaKey: process.env.ALPHA_API_KEY ?? 'sk_test_m01_alpha_secret_12345',
  alphaMerchantId: '01900000-0000-7000-8000-000000000001',
  betaKey: process.env.BETA_API_KEY ?? 'sk_test_m02_beta_secret_67890',
  betaMerchantId: '01900000-0000-7000-8000-000000000002',
  cbOpenWaitSec: Number(process.env.CB_OPEN_WAIT_SEC ?? 15),
  cbHalfOpenCalls: Number(process.env.CB_HALF_OPEN_CALLS ?? 5),
  httpTimeoutMs: Number(process.env.E2E_HTTP_TIMEOUT_MS ?? 15_000),
  pollTimeoutMs: Number(process.env.E2E_POLL_TIMEOUT_MS ?? 20_000),
};

const RUN_ID = `${Date.now().toString(36)}_${crypto.randomBytes(3).toString('hex')}`;
const TODAY_UTC = new Date().toISOString().slice(0, 10);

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

function queryPsql(sql) {
  const stdout = execFileSync(
    PSQL_BIN,
    [CONFIG.databaseUrl, '-v', 'ON_ERROR_STOP=1', '-X', '-q', '-t', '-A', '-F', '|', '-c', sql],
    { encoding: 'utf8' }
  );
  return stdout
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter((line) => line.length > 0)
    .map((line) => line.split('|'));
}

function sqlLiteral(value) {
  return `'${String(value).replace(/'/g, "''")}'`;
}

function sleep(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

async function httpRequest(url, options = {}) {
  const { method = 'GET', headers = {}, body, timeoutMs = CONFIG.httpTimeoutMs } = options;
  const reqHeaders = { ...headers };
  let serializedBody;
  if (body !== undefined) {
    serializedBody = typeof body === 'string' ? body : JSON.stringify(body);
    if (!reqHeaders['Content-Type'] && !reqHeaders['content-type']) {
      reqHeaders['Content-Type'] = 'application/json';
    }
  }

  const startedAt = performance.now();
  const res = await fetch(url, {
    method,
    headers: reqHeaders,
    body: serializedBody,
    signal: AbortSignal.timeout(timeoutMs),
  });
  const elapsedMs = performance.now() - startedAt;
  const text = await res.text();
  let json = null;
  if (text.length > 0) {
    try {
      json = JSON.parse(text);
    } catch {
      json = null;
    }
  }
  return {
    status: res.status,
    headers: res.headers,
    text,
    json,
    elapsedMs,
  };
}

function gwHeaders(apiKey, extra = {}) {
  return {
    Authorization: `Bearer ${apiKey}`,
    ...extra,
  };
}

async function flushGatewayCache() {
  for (let attempt = 0; attempt < 5; attempt += 1) {
    const res = await httpRequest(`${CONFIG.gatewayUrl}/v1/dev/cache/flush`, {
      method: 'POST',
      headers: gwHeaders(CONFIG.alphaKey),
      body: {},
    });
    if (res.status === 200) {
      return;
    }
    if (res.status === 429) {
      const retryAfterSec = Math.max(1, Number(res.headers.get('retry-after') ?? '1'));
      await sleep(retryAfterSec * 1000);
      continue;
    }
    throw new Error(`Unexpected status ${res.status} flushing gateway cache: ${res.text}`);
  }
  throw new Error('Failed to flush gateway cache after retries');
}

async function resetSimulator() {
  const res = await httpRequest(`${CONFIG.simulatorUrl}/sim/reset`, {
    method: 'POST',
    body: {},
  });
  assert.equal(res.status, 200, `POST /sim/reset failed: ${res.status} ${res.text}`);
}

async function pollUntil(description, fn, timeoutMs = CONFIG.pollTimeoutMs, intervalMs = 400) {
  const deadline = Date.now() + timeoutMs;
  let lastError = null;
  while (Date.now() < deadline) {
    try {
      const val = await fn();
      if (val) return val;
    } catch (err) {
      lastError = err;
    }
    await sleep(intervalMs);
  }
  const suffix = lastError ? ` (last error: ${lastError.message})` : '';
  throw new Error(`Timed out after ${timeoutMs}ms waiting for: ${description}${suffix}`);
}

function parseSignatureHeader(headerValue) {
  assert.equal(typeof headerValue, 'string', 'PayStream-Signature header must be present');
  const parts = headerValue.split(',').map((s) => s.trim());
  let t = null;
  let v1 = null;
  for (const part of parts) {
    if (part.startsWith('t=')) t = part.slice(2);
    else if (part.startsWith('v1=')) v1 = part.slice(3);
  }
  assert.ok(t && /^\d+$/.test(t), `Invalid signature timestamp in header: ${headerValue}`);
  assert.ok(v1 && /^[0-9a-f]{64}$/i.test(v1), `Invalid v1 hex digest in header: ${headerValue}`);
  return { timestampSec: Number(t), v1Hex: v1.toLowerCase() };
}

function verifyWebhookSignature(rawBody, signatureHeader, secret, nowSec = Math.floor(Date.now() / 1000)) {
  if (!signatureHeader || typeof rawBody !== 'string') {
    return { ok: false, reason: 'missing_signature_or_body' };
  }
  let parsed;
  try {
    parsed = parseSignatureHeader(signatureHeader);
  } catch (err) {
    return { ok: false, reason: err.message };
  }
  if (Math.abs(nowSec - parsed.timestampSec) > 300) {
    return { ok: false, reason: 'timestamp_stale_or_future' };
  }
  const expectedHex = crypto
    .createHmac('sha256', secret)
    .update(`${parsed.timestampSec}.${rawBody}`, 'utf8')
    .digest('hex');

  const actualBuf = Buffer.from(parsed.v1Hex, 'hex');
  const expectedBuf = Buffer.from(expectedHex, 'hex');
  if (actualBuf.length !== expectedBuf.length) {
    return { ok: false, reason: 'length_mismatch' };
  }
  const match = crypto.timingSafeEqual(actualBuf, expectedBuf);
  return match ? { ok: true } : { ok: false, reason: 'hmac_mismatch' };
}

function flipOneByte(text) {
  assert.ok(text.length > 0, 'Cannot tamper empty payload');
  const buf = Buffer.from(text, 'utf8');
  const idx = Math.floor(buf.length / 2);
  buf[idx] = buf[idx] === 0x20 ? 0x21 : buf[idx] ^ 0x01;
  return buf.toString('utf8');
}

function listenServer(server, host, port = 0) {
  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(port, host, () => {
      server.off('error', reject);
      const addr = server.address();
      resolve(typeof addr === 'object' && addr ? addr.port : port);
    });
  });
}

function closeServer(server) {
  return new Promise((resolve) => {
    server.close(() => resolve());
  });
}

// ==================== Test Cases ====================

async function testHealthAndReadiness() {
  const targets = [
    { name: 'core-api', base: CONFIG.coreApiUrl, hasMetrics: true },
    { name: 'core-worker', base: CONFIG.coreWorkerUrl, hasMetrics: true },
    { name: 'gateway', base: CONFIG.gatewayUrl, hasMetrics: true },
    { name: 'simulator', base: CONFIG.simulatorUrl, hasMetrics: false },
  ];

  for (const t of targets) {
    const hz = await httpRequest(`${t.base}/healthz`);
    assert.equal(hz.status, 200, `${t.name} /healthz expected 200, got ${hz.status}: ${hz.text}`);
    assert.ok(
      hz.json && (hz.json.status === 'ok' || hz.json.status === 'ready'),
      `${t.name} /healthz unexpected body: ${hz.text}`
    );

    const rz = await httpRequest(`${t.base}/readyz`);
    assert.equal(rz.status, 200, `${t.name} /readyz expected 200, got ${rz.status}: ${rz.text}`);
    assert.ok(
      rz.json && (rz.json.status === 'ok' || rz.json.status === 'ready'),
      `${t.name} /readyz unexpected body: ${rz.text}`
    );

    if (t.hasMetrics) {
      const m = await httpRequest(`${t.base}/metrics`);
      assert.equal(m.status, 200, `${t.name} /metrics expected 200, got ${m.status}`);
    }
  }
}

async function testIdempotencyStormMismatchAndCacheFlush() {
  await flushGatewayCache();

  const idemKey = `e2e-idem-storm-${RUN_ID}`;
  const orderRef = `e2e_storm_${RUN_ID}`;
  const payload = {
    order_reference: orderRef,
    amount_minor: 15000,
    currency: 'INR',
    capture_method: 'MANUAL',
    payment_token: 'tok_approve',
  };

  const storm = await Promise.all(
    Array.from({ length: 100 }, () =>
      httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
        method: 'POST',
        headers: gwHeaders(CONFIG.alphaKey, { 'Idempotency-Key': idemKey }),
        body: payload,
      })
    )
  );

  const created = storm.filter((r) => r.status === 201);
  const inProgress = storm.filter((r) => r.status === 409);
  const unexpected = storm.filter((r) => r.status !== 201 && r.status !== 409);

  assert.equal(
    unexpected.length,
    0,
    `Unexpected statuses in 100x idempotency storm: ${unexpected
      .slice(0, 5)
      .map((r) => `${r.status}:${r.text}`)
      .join(', ')}`
  );
  assert.ok(created.length >= 1, 'Expected at least 1 HTTP 201 response in storm');
  for (const r of inProgress) {
    assert.equal(r.json?.error?.code, 'idempotency_in_progress');
  }

  const paymentIds = new Set(created.map((r) => r.json?.id));
  assert.equal(paymentIds.size, 1, `Expected 1 unique payment ID, got ${paymentIds.size}`);
  const payment = created[0].json;
  assert.equal(payment.status, 'AUTHORIZED');

  const nonReplayCount = created.filter(
    (r) => (r.headers.get('x-idempotent-replay') ?? 'false') === 'false'
  ).length;
  assert.equal(nonReplayCount, 1, `Expected exactly 1 original non-replay 201, got ${nonReplayCount}`);

  // Verify DB has exactly 1 row for this order_reference
  const dbRows = queryPsql(
    `SELECT COUNT(*) FROM payments WHERE merchant_id = ${sqlLiteral(
      CONFIG.alphaMerchantId
    )} AND order_reference = ${sqlLiteral(orderRef)};`
  );
  assert.equal(Number(dbRows[0][0]), 1, 'Expected exactly 1 payments row in Postgres');

  // Verify simulator recorded charge_count === 1
  const simStat1 = await httpRequest(`${CONFIG.simulatorUrl}/sim/stats/${payment.acquirer_ref}`);
  assert.equal(simStat1.status, 200);
  assert.equal(simStat1.json?.charge_count, 1, 'Expected simulator charge_count === 1');

  // Payload mismatch on reused idempotency key -> 422 idempotency_key_reuse
  const mismatchRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.alphaKey, { 'Idempotency-Key': idemKey }),
    body: { ...payload, amount_minor: 20000 },
  });
  assert.equal(mismatchRes.status, 422, `Expected 422 on payload mismatch, got ${mismatchRes.status}`);
  assert.equal(mismatchRes.json?.error?.code, 'idempotency_key_reuse');

  // Flush gateway Tier-1 cache -> verify mismatched payload (422) does NOT poison Tier-1 against valid retry
  await flushGatewayCache();

  const postFlushMismatch = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.alphaKey, { 'Idempotency-Key': idemKey }),
    body: { ...payload, amount_minor: 20000 },
  });
  assert.equal(
    postFlushMismatch.status,
    422,
    `Expected 422 on post-flush payload mismatch, got ${postFlushMismatch.status}`
  );
  assert.equal(postFlushMismatch.json?.error?.code, 'idempotency_key_reuse');

  // Replay original valid payload after post-flush 422 -> must replay 201 from Postgres Tier-2 without new charge
  const tier2Replay = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.alphaKey, { 'Idempotency-Key': idemKey }),
    body: payload,
  });
  assert.equal(tier2Replay.status, 201, `Expected 201 on Tier-2 replay, got ${tier2Replay.status}`);
  assert.equal(
    tier2Replay.headers.get('x-idempotent-replay'),
    'true',
    'Expected X-Idempotent-Replay: true after cache flush'
  );
  assert.equal(tier2Replay.json?.id, payment.id);

  const simStat2 = await httpRequest(`${CONFIG.simulatorUrl}/sim/stats/${payment.acquirer_ref}`);
  assert.equal(simStat2.json?.charge_count, 1, 'Expected charge_count to remain 1 after Tier-2 replay');
}

async function testRateLimiterBurst() {
  // Flush gateway cache so Beta (burst_capacity=40, rps=20) starts with a full bucket
  await flushGatewayCache();

  const responses = await Promise.all(
    Array.from({ length: 80 }, () =>
      httpRequest(`${CONFIG.gatewayUrl}/v1/payments?limit=1`, {
        method: 'GET',
        headers: gwHeaders(CONFIG.betaKey),
      })
    )
  );

  const ok = responses.filter((r) => r.status === 200);
  const limited = responses.filter((r) => r.status === 429);
  const others = responses.filter((r) => r.status !== 200 && r.status !== 429);

  assert.equal(others.length, 0, `Unexpected statuses in rate limit burst: ${others.map((r) => r.status)}`);
  assert.ok(ok.length >= 40 && ok.length <= 50, `Expected ~40 allowed for Beta burst=40, got ${ok.length}`);
  assert.ok(limited.length >= 30, `Expected >=30 rate-limited 429 responses, got ${limited.length}`);

  for (const r of limited) {
    assert.equal(r.json?.error?.code, 'rate_limited');
    const retryAfter = Number(r.headers.get('retry-after'));
    assert.ok(Number.isFinite(retryAfter) && retryAfter >= 1, `Expected valid Retry-After on 429`);
  }

  const limitHeader = Number(ok[0].headers.get('x-ratelimit-limit'));
  assert.equal(limitHeader, 40, 'Expected X-RateLimit-Limit: 40 for Beta');

  // Restore clean buckets for subsequent tests
  await flushGatewayCache();
}

async function testConcurrentCaptureAndRefundCeiling() {
  const createRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.alphaKey, {
      'Idempotency-Key': `e2e-capref-create-${RUN_ID}`,
    }),
    body: {
      order_reference: `e2e_capref_${RUN_ID}`,
      amount_minor: 50,
      currency: 'INR',
      capture_method: 'MANUAL',
      payment_token: 'tok_approve',
    },
  });
  assert.equal(createRes.status, 201, `Create payment failed: ${createRes.text}`);
  const paymentId = createRes.json.id;
  assert.equal(createRes.json.status, 'AUTHORIZED');

  // 50 parallel captures on 1 AUTHORIZED payment -> 1x 200, 49x 409 invalid_state_transition
  const captureResults = await Promise.all(
    Array.from({ length: 50 }, (_, idx) =>
      httpRequest(`${CONFIG.gatewayUrl}/v1/payments/${paymentId}/capture`, {
        method: 'POST',
        headers: gwHeaders(CONFIG.alphaKey, {
          'Idempotency-Key': `e2e-cap-${RUN_ID}-${idx}`,
        }),
        body: {},
      })
    )
  );

  const cap200 = captureResults.filter((r) => r.status === 200);
  const cap409 = captureResults.filter((r) => r.status === 409);
  const capOther = captureResults.filter((r) => r.status !== 200 && r.status !== 409);

  assert.equal(capOther.length, 0, `Unexpected capture statuses: ${capOther.map((r) => r.status)}`);
  assert.equal(cap200.length, 1, `Expected exactly 1 capture 200, got ${cap200.length}`);
  assert.equal(cap409.length, 49, `Expected exactly 49 capture 409s, got ${cap409.length}`);
  assert.equal(cap200[0].json?.status, 'CAPTURED');
  assert.equal(cap200[0].json?.captured_minor, 50);
  for (const r of cap409) {
    assert.equal(r.json?.error?.code, 'invalid_state_transition');
  }

  // Reset rate-limit bucket, then warm gateway status cache to prove refund invalidates stale CAPTURED entry
  await flushGatewayCache();

  const warmGet1 = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments/${paymentId}`, {
    headers: gwHeaders(CONFIG.alphaKey),
  });
  assert.equal(warmGet1.status, 200);
  assert.equal(warmGet1.json?.status, 'CAPTURED');

  const warmGet2 = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments/${paymentId}`, {
    headers: gwHeaders(CONFIG.alphaKey),
  });
  assert.equal(warmGet2.status, 200);
  assert.equal(warmGet2.headers.get('x-cache'), 'HIT', 'Expected status cache HIT before refunds');

  // Allow 2 tokens consumed by warm GETs to refill (50 rps -> ~7 tokens in 150ms) so all 100 parallel refunds fit in burst=100
  await sleep(150);

  // 100 parallel 1-minor refunds on 50 -> 50x 201, 50x 422 amount_exceeds_limit
  const refundResults = await Promise.all(
    Array.from({ length: 100 }, (_, idx) =>
      httpRequest(`${CONFIG.gatewayUrl}/v1/payments/${paymentId}/refunds`, {
        method: 'POST',
        headers: gwHeaders(CONFIG.alphaKey, {
          'Idempotency-Key': `e2e-ref-${RUN_ID}-${idx}`,
        }),
        body: {
          amount_minor: 1,
          reason: `concurrent_refund_${idx}`,
        },
      })
    )
  );

  const ref201 = refundResults.filter((r) => r.status === 201);
  const ref422 = refundResults.filter((r) => r.status === 422);
  const refOther = refundResults.filter((r) => r.status !== 201 && r.status !== 422);

  assert.equal(
    refOther.length,
    0,
    `Unexpected refund statuses: ${refOther.map((r) => `${r.status}:${r.text}`).join(', ')}`
  );
  assert.equal(ref201.length, 50, `Expected exactly 50 refund 201s, got ${ref201.length}`);
  assert.equal(ref422.length, 50, `Expected exactly 50 refund 422s, got ${ref422.length}`);
  for (const r of ref422) {
    assert.equal(r.json?.error?.code, 'amount_exceeds_limit');
  }

  // Wait briefly for rate-limit refill (without flushing cache!) so GET proves refund invalidated pay:v1 cache
  await sleep(150);

  // Verify GET /v1/payments/{id} reflects REFUNDED & refunded_minor === 50 (cache invalidated!)
  const finalGet = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments/${paymentId}`, {
    headers: gwHeaders(CONFIG.alphaKey),
  });
  assert.equal(finalGet.status, 200);
  assert.equal(finalGet.json?.refunded_minor, 50);
  assert.equal(finalGet.json?.status, 'REFUNDED');

  // Verify ledger postings: 1 CAPTURE + 50 REFUNDs, each balanced
  const ledgerRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments/${paymentId}/ledger`, {
    headers: gwHeaders(CONFIG.alphaKey),
  });
  assert.equal(ledgerRes.status, 200);
  const txns = ledgerRes.json;
  assert.ok(Array.isArray(txns));
  assert.equal(txns.filter((t) => t.kind === 'CAPTURE').length, 1);
  assert.equal(txns.filter((t) => t.kind === 'REFUND').length, 50);
  for (const txn of txns) {
    const debits = txn.entries
      .filter((e) => e.direction === 'D')
      .reduce((acc, e) => acc + e.amount_minor, 0);
    const credits = txn.entries
      .filter((e) => e.direction === 'C')
      .reduce((acc, e) => acc + e.amount_minor, 0);
    assert.equal(debits, credits, `Unbalanced ledger txn ${txn.id}`);
  }

  await flushGatewayCache();
}

async function testTimeoutRecovery() {
  const createRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.alphaKey, {
      'Idempotency-Key': `e2e-timeout-${RUN_ID}`,
    }),
    body: {
      order_reference: `e2e_timeout_${RUN_ID}`,
      amount_minor: 25000,
      currency: 'INR',
      capture_method: 'MANUAL',
      payment_token: 'tok_timeout_after',
    },
  });
  assert.equal(createRes.status, 202, `Expected 202 PENDING_ACQUIRER, got ${createRes.status}: ${createRes.text}`);
  assert.equal(createRes.json?.status, 'PENDING_ACQUIRER');
  const paymentId = createRes.json.id;
  const acquirerRef = createRes.json.acquirer_ref;

  const resolved = await pollUntil(
    `payment ${paymentId} inquiry recovery to AUTHORIZED`,
    async () => {
      const getRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments/${paymentId}`, {
        headers: gwHeaders(CONFIG.alphaKey),
      });
      if (getRes.status === 200 && getRes.json?.status === 'AUTHORIZED') {
        return getRes.json;
      }
      return null;
    },
    CONFIG.pollTimeoutMs,
    500
  );
  assert.equal(resolved.status, 'AUTHORIZED');

  const simStat = await httpRequest(`${CONFIG.simulatorUrl}/sim/stats/${acquirerRef}`);
  assert.equal(simStat.status, 200);
  assert.equal(simStat.json?.charge_count, 1, 'Expected charge_count === 1 after inquiry recovery');

  const eventsRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments/${paymentId}/events`, {
    headers: gwHeaders(CONFIG.alphaKey),
  });
  assert.equal(eventsRes.status, 200);
  assert.ok(
    eventsRes.json.some((e) => e.to_status === 'AUTHORIZED' && e.actor === 'INQUIRY_WORKER'),
    'Expected INQUIRY_WORKER AUTHORIZED event in payment_events'
  );
}

async function testWebhooksHmacSsrfAndReplay() {
  const secret = `whsec_e2e_${RUN_ID}_1234567890`;
  const receivedDeliveries = [];
  let ssrfSocketConnections = 0;
  let ssrfHttpRequests = 0;

  const recvServer = http.createServer((req, res) => {
    const chunks = [];
    req.on('data', (c) => chunks.push(c));
    req.on('end', () => {
      const rawBody = Buffer.concat(chunks).toString('utf8');
      const sigHeader = req.headers['paystream-signature'];
      const verification = verifyWebhookSignature(rawBody, sigHeader, secret);
      let parsed = null;
      try {
        parsed = JSON.parse(rawBody);
      } catch {
        parsed = null;
      }
      receivedDeliveries.push({
        rawBody,
        sigHeader,
        verification,
        parsed,
      });
      if (verification.ok) {
        res.writeHead(200, { 'Content-Type': 'application/json' });
        res.end('{"received":true}');
      } else {
        res.writeHead(401, { 'Content-Type': 'application/json' });
        res.end(JSON.stringify({ error: verification.reason }));
      }
    });
  });

  const ssrfServer = http.createServer((_req, res) => {
    ssrfHttpRequests += 1;
    res.writeHead(200);
    res.end('should-never-reach');
  });
  ssrfServer.on('connection', () => {
    ssrfSocketConnections += 1;
  });

  const createdEndpointIds = [];

  try {
    const recvPort = await listenServer(recvServer, '127.0.0.1', 0);
    let ssrfPort;
    try {
      ssrfPort = await listenServer(ssrfServer, '127.0.0.1', 9999);
    } catch {
      ssrfPort = await listenServer(ssrfServer, '127.0.0.1', 0);
    }

    const receiverUrl = process.env.E2E_WEBHOOK_RECEIVER_URL ?? `http://localhost:${recvPort}/webhook`;
    const ssrfLoopbackUrl = `http://127.0.0.1:${ssrfPort}/ssrf`;
    const ssrfMetadataUrl = 'http://169.254.169.254/latest';

    // Register 3 endpoints: 2 SSRF targets + 1 legitimate local receiver
    const epMeta = await httpRequest(`${CONFIG.gatewayUrl}/v1/webhook-endpoints`, {
      method: 'POST',
      headers: gwHeaders(CONFIG.alphaKey),
      body: { url: ssrfMetadataUrl, secret_current: secret },
    });
    assert.equal(epMeta.status, 201, `Register metadata SSRF endpoint failed: ${epMeta.text}`);
    createdEndpointIds.push(epMeta.json.id);

    const epLoopback = await httpRequest(`${CONFIG.gatewayUrl}/v1/webhook-endpoints`, {
      method: 'POST',
      headers: gwHeaders(CONFIG.alphaKey),
      body: { url: ssrfLoopbackUrl, secret_current: secret },
    });
    assert.equal(epLoopback.status, 201, `Register 127.0.0.1 SSRF endpoint failed: ${epLoopback.text}`);
    createdEndpointIds.push(epLoopback.json.id);

    const epRecv = await httpRequest(`${CONFIG.gatewayUrl}/v1/webhook-endpoints`, {
      method: 'POST',
      headers: gwHeaders(CONFIG.alphaKey),
      body: { url: receiverUrl, secret_current: secret },
    });
    assert.equal(epRecv.status, 201, `Register receiver endpoint failed: ${epRecv.text}`);
    createdEndpointIds.push(epRecv.json.id);

    // Trigger an event via POST /v1/payments
    const payRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
      method: 'POST',
      headers: gwHeaders(CONFIG.alphaKey, {
        'Idempotency-Key': `e2e-wh-${RUN_ID}`,
      }),
      body: {
        order_reference: `e2e_wh_${RUN_ID}`,
        amount_minor: 12000,
        currency: 'INR',
        capture_method: 'MANUAL',
        payment_token: 'tok_approve',
      },
    });
    assert.equal(payRes.status, 201, `Webhook trigger payment failed: ${payRes.text}`);
    const paymentId = payRes.json.id;

    // Poll webhook deliveries for all 3 endpoints
    const settledDeliveries = await pollUntil(
      'webhook deliveries (2 ssrf_blocked + 1 delivered)',
      async () => {
        const listRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/webhook-deliveries`, {
          headers: gwHeaders(CONFIG.alphaKey),
        });
        assert.equal(listRes.status, 200);
        const items = listRes.json.filter(
          (d) =>
            createdEndpointIds.includes(d.endpoint_id) &&
            d.payload?.data?.id === paymentId
        );
        const byEndpoint = new Map(items.map((d) => [d.endpoint_id, d]));
        const dMeta = byEndpoint.get(epMeta.json.id);
        const dLoop = byEndpoint.get(epLoopback.json.id);
        const dRecv = byEndpoint.get(epRecv.json.id);
        if (!dMeta || !dLoop || !dRecv) return null;
        const terminal = (s) => s === 'DELIVERED' || s === 'DEAD_LETTERED';
        if (terminal(dMeta.status) && terminal(dLoop.status) && terminal(dRecv.status)) {
          return { dMeta, dLoop, dRecv };
        }
        return null;
      },
      CONFIG.pollTimeoutMs,
      500
    );

    assert.equal(settledDeliveries.dMeta.status, 'DEAD_LETTERED');
    assert.equal(settledDeliveries.dMeta.last_error, 'ssrf_blocked');
    assert.equal(settledDeliveries.dLoop.status, 'DEAD_LETTERED');
    assert.equal(settledDeliveries.dLoop.last_error, 'ssrf_blocked');

    assert.equal(
      ssrfSocketConnections,
      0,
      `SSRF target received ${ssrfSocketConnections} TCP connection(s)! Expected 0.`
    );
    assert.equal(ssrfHttpRequests, 0, 'SSRF target must receive 0 HTTP requests');

    if (
      settledDeliveries.dRecv.status === 'DEAD_LETTERED' &&
      settledDeliveries.dRecv.last_error === 'ssrf_blocked'
    ) {
      throw new Error(
        `Local webhook receiver (${receiverUrl}) was blocked with ssrf_blocked. ` +
          'Start core-worker with WEBHOOK_ALLOW_HOSTS=localhost (keeping 127.0.0.1 & 169.254.169.254 blocked) ' +
          'or set E2E_WEBHOOK_RECEIVER_URL.'
      );
    }

    assert.equal(settledDeliveries.dRecv.status, 'DELIVERED');
    const matchingDeliveries = () =>
      receivedDeliveries.filter((d) => d.parsed?.data?.id === paymentId);
    const beforeReplayDeliveries = matchingDeliveries();
    assert.equal(
      beforeReplayDeliveries.length,
      1,
      `Expected 1 webhook HTTP delivery on local receiver for payment ${paymentId}, got ${beforeReplayDeliveries.length}`
    );
    const firstDelivery = beforeReplayDeliveries[0];
    assert.equal(
      firstDelivery.verification.ok,
      true,
      `Valid HMAC verification failed: ${firstDelivery.verification.reason}`
    );
    const originalEventId = firstDelivery.parsed?.id;
    assert.ok(typeof originalEventId === 'string' && originalEventId.startsWith('evt_'));

    // Verify 1-byte tamper rejection
    const tamperedBody = flipOneByte(firstDelivery.rawBody);
    const tamperResult = verifyWebhookSignature(tamperedBody, firstDelivery.sigHeader, secret);
    assert.equal(tamperResult.ok, false, '1-byte tampered payload MUST fail HMAC verification');

    // Verify stale (> 5 min / 301s) timestamp rejection
    const { timestampSec } = parseSignatureHeader(firstDelivery.sigHeader);
    const staleResult = verifyWebhookSignature(
      firstDelivery.rawBody,
      firstDelivery.sigHeader,
      secret,
      timestampSec + 301
    );
    assert.equal(staleResult.ok, false, 'Stale (>300s) signature MUST fail verification');
    assert.equal(staleResult.reason, 'timestamp_stale_or_future');

    // Replay delivery via POST /v1/webhook-deliveries/{id}/replay
    const replayRes = await httpRequest(
      `${CONFIG.gatewayUrl}/v1/webhook-deliveries/${settledDeliveries.dRecv.id}/replay`,
      {
        method: 'POST',
        headers: gwHeaders(CONFIG.alphaKey),
        body: {},
      }
    );
    assert.equal(replayRes.status, 202, `Webhook replay expected 202, got ${replayRes.status}: ${replayRes.text}`);

    await pollUntil(
      'replayed webhook delivery received and marked DELIVERED',
      async () => {
        if (matchingDeliveries().length < 2) return null;
        const listRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/webhook-deliveries`, {
          headers: gwHeaders(CONFIG.alphaKey),
        });
        const item = listRes.json.find((d) => d.id === settledDeliveries.dRecv.id);
        return item && item.status === 'DELIVERED' ? item : null;
      },
      CONFIG.pollTimeoutMs,
      400
    );

    const afterReplayDeliveries = matchingDeliveries();
    assert.equal(
      afterReplayDeliveries.length,
      2,
      `Expected 2 webhook HTTP deliveries after replay for payment ${paymentId}, got ${afterReplayDeliveries.length}`
    );
    assert.equal(afterReplayDeliveries[1].verification.ok, true);
    assert.equal(
      afterReplayDeliveries[1].parsed?.id,
      originalEventId,
      'Replayed webhook delivery must preserve identical event.id'
    );
  } finally {
    if (createdEndpointIds.length > 0) {
      const idList = createdEndpointIds.map(sqlLiteral).join(', ');
      try {
        queryPsql(`UPDATE webhook_endpoints SET enabled = FALSE WHERE id IN (${idList});`);
      } catch {
        // Best-effort cleanup
      }
    }
    await closeServer(recvServer);
    await closeServer(ssrfServer);
  }
}

async function testSettlementIdempotency() {
  // Ensure Beta Retail (USD, fee_bps=250) has at least one fresh CAPTURED payment today
  const payRes = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.betaKey, {
      'Idempotency-Key': `e2e-settle-beta-${RUN_ID}`,
    }),
    body: {
      order_reference: `e2e_settle_beta_${RUN_ID}`,
      amount_minor: 10000,
      currency: 'USD',
      capture_method: 'AUTOMATIC',
      payment_token: 'tok_approve',
    },
  });
  assert.equal(payRes.status, 201, `Beta payment for settlement failed: ${payRes.text}`);
  assert.equal(payRes.json.status, 'CAPTURED');

  const run1 = await httpRequest(`${CONFIG.gatewayUrl}/v1/settlements/run`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.betaKey),
    body: { settlement_date: TODAY_UTC },
  });
  assert.equal(run1.status, 200, `Settlement run 1 failed: ${run1.text}`);
  assert.ok(Array.isArray(run1.json) && run1.json.length >= 1, 'Expected >=1 settlement row');

  const run2 = await httpRequest(`${CONFIG.gatewayUrl}/v1/settlements/run`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.betaKey),
    body: { settlement_date: TODAY_UTC },
  });
  assert.equal(run2.status, 200, `Settlement run 2 failed: ${run2.text}`);
  assert.equal(run2.json.length, run1.json.length, 'Rerunning settlement created extra rows');

  const ids1 = run1.json.map((s) => s.id).sort();
  const ids2 = run2.json.map((s) => s.id).sort();
  assert.deepEqual(ids2, ids1, 'Settlement IDs must be identical across reruns');

  const dbSettlements = queryPsql(
    `SELECT id, net_payout_minor, status FROM settlements WHERE merchant_id = ${sqlLiteral(
      CONFIG.betaMerchantId
    )} AND settlement_date = ${sqlLiteral(TODAY_UTC)} AND currency = 'USD';`
  );
  assert.equal(dbSettlements.length, 1, 'Expected exactly 1 Beta USD settlement row for date');
  const settlementId = dbSettlements[0][0];
  assert.equal(dbSettlements[0][2], 'PAID');

  const payoutTxns = queryPsql(
    `SELECT COUNT(*) FROM ledger_txns WHERE idempotency_ref = ${sqlLiteral(`payout:${settlementId}`)};`
  );
  assert.equal(Number(payoutTxns[0][0]), 1, 'Expected exactly 1 MERCHANT_PAYOUT ledger txn');
}

async function testThreeWayReconciliation() {
  // Create 5 fresh AUTOMATIC CAPTURED payments for Alpha so each break type has a dedicated acquirer_ref
  const refs = [];
  for (let i = 0; i < 5; i += 1) {
    const res = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
      method: 'POST',
      headers: gwHeaders(CONFIG.alphaKey, {
        'Idempotency-Key': `e2e-recon-pay-${RUN_ID}-${i}`,
      }),
      body: {
        order_reference: `e2e_recon_${RUN_ID}_${i}`,
        amount_minor: 10000 + i * 1000,
        currency: 'INR',
        capture_method: 'AUTOMATIC',
        payment_token: 'tok_approve',
      },
    });
    assert.equal(res.status, 201, `Create recon payment ${i} failed: ${res.text}`);
    refs.push(res.json.acquirer_ref);
  }

  const [refDrop, refAmount, refFee, refDup, refShift] = refs;
  const phantomRef = `acq_e2e_phantom_${RUN_ID}`;

  const seedRes = await httpRequest(`${CONFIG.simulatorUrl}/sim/settlements/seed-breaks`, {
    method: 'POST',
    body: {
      date: TODAY_UTC,
      replace: true,
      breaks: [
        { type: 'MISSING_AT_ACQUIRER', acquirer_ref: refDrop },
        {
          type: 'MISSING_INTERNALLY',
          acquirer_ref: phantomRef,
          tx_type: 'CAPTURE',
          amount_minor: 9500,
          currency: 'INR',
          fee_minor: 190,
        },
        { type: 'AMOUNT_MISMATCH', acquirer_ref: refAmount, delta_minor: 500 },
        { type: 'FEE_MISMATCH', acquirer_ref: refFee, delta_minor: 100 },
        { type: 'DUPLICATE', acquirer_ref: refDup },
        { type: 'TIMING_DIFFERENCE', acquirer_ref: refShift },
      ],
    },
  });
  assert.equal(seedRes.status, 200, `seed-breaks failed: ${seedRes.text}`);

  const reconRun1 = await httpRequest(`${CONFIG.gatewayUrl}/v1/reconciliation/run`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.alphaKey),
    body: { settlement_date: TODAY_UTC },
  });
  assert.equal(reconRun1.status, 200, `Reconciliation run 1 failed: ${reconRun1.text}`);
  assert.equal(reconRun1.json.status, 'COMPLETED');

  const breaks1Res = await httpRequest(
    `${CONFIG.gatewayUrl}/v1/reconciliation/runs/${reconRun1.json.id}/breaks`,
    { headers: gwHeaders(CONFIG.alphaKey) }
  );
  assert.equal(breaks1Res.status, 200, `Fetch recon breaks 1 failed: ${breaks1Res.text}`);
  const breaks1 = breaks1Res.json;

  const expectedTypes = [
    'MISSING_AT_ACQUIRER',
    'MISSING_INTERNALLY',
    'AMOUNT_MISMATCH',
    'FEE_MISMATCH',
    'DUPLICATE',
    'TIMING_DIFFERENCE',
  ];
  const observedTypes = new Set(breaks1.map((b) => b.break_type));
  for (const t of expectedTypes) {
    assert.ok(observedTypes.has(t), `Missing expected recon break type ${t}`);
  }

  const dbCountBefore = Number(
    queryPsql(`SELECT COUNT(*) FROM recon_breaks WHERE settlement_date = ${sqlLiteral(TODAY_UTC)};`)[0][0]
  );

  // Rerun reconciliation -> zero duplicate breaks
  const reconRun2 = await httpRequest(`${CONFIG.gatewayUrl}/v1/reconciliation/run`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.alphaKey),
    body: { settlement_date: TODAY_UTC },
  });
  assert.equal(reconRun2.status, 200, `Reconciliation run 2 failed: ${reconRun2.text}`);

  const breaks2Res = await httpRequest(
    `${CONFIG.gatewayUrl}/v1/reconciliation/runs/${reconRun2.json.id}/breaks`,
    { headers: gwHeaders(CONFIG.alphaKey) }
  );
  assert.equal(breaks2Res.status, 200);
  assert.equal(
    breaks2Res.json.length,
    breaks1.length,
    'Rerunning reconciliation must not create duplicate breaks'
  );

  const dbCountAfter = Number(
    queryPsql(`SELECT COUNT(*) FROM recon_breaks WHERE settlement_date = ${sqlLiteral(TODAY_UTC)};`)[0][0]
  );
  assert.equal(dbCountAfter, dbCountBefore, 'DB recon_breaks count changed on rerun');

  // Resolve an OPEN break with create_adjustment: true (prefer the newly created phantom or fee break)
  const targetBreak =
    breaks2Res.json.find((b) => b.acquirer_ref === refFee && b.status === 'OPEN') ??
    breaks2Res.json.find((b) => b.acquirer_ref === phantomRef && b.status === 'OPEN') ??
    breaks2Res.json.find((b) => b.status === 'OPEN');
  assert.ok(targetBreak, 'Expected at least one OPEN break to resolve');

  const resolveRes = await httpRequest(
    `${CONFIG.gatewayUrl}/v1/reconciliation/breaks/${targetBreak.id}/resolve`,
    {
      method: 'POST',
      headers: gwHeaders(CONFIG.alphaKey),
      body: {
        status: 'RESOLVED',
        resolution_note: `e2e adjustment ${RUN_ID}`,
        create_adjustment: true,
        adjustment_amount_minor: 100,
        currency: 'INR',
      },
    }
  );
  assert.equal(resolveRes.status, 200, `Resolve break failed: ${resolveRes.text}`);
  assert.equal(resolveRes.json.status, 'RESOLVED');
  assert.ok(resolveRes.json.adjustment_txn_id, 'Expected adjustment_txn_id after create_adjustment=true');
  assert.ok(resolveRes.json.resolved_at, 'Expected resolved_at timestamp');
}

async function testCircuitBreakerChaosAndRecovery() {
  await flushGatewayCache();

  // Trip breaker from CLOSED -> OPEN using tok_error_500 (window=20, min_calls=10, failure_rate>=50%)
  let tripped = false;
  for (let i = 0; i < 22; i += 1) {
    const res = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
      method: 'POST',
      headers: gwHeaders(CONFIG.alphaKey, {
        'Idempotency-Key': `e2e-cb-err-${RUN_ID}-${i}`,
      }),
      body: {
        order_reference: `e2e_cb_err_${RUN_ID}_${i}`,
        amount_minor: 5000,
        currency: 'INR',
        capture_method: 'MANUAL',
        payment_token: 'tok_error_500',
      },
    });
    assert.equal(
      res.status,
      503,
      `Expected 503 for tok_error_500, got ${res.status}: ${res.text}`
    );
    assert.equal(res.json?.error?.code, 'acquirer_unavailable');

    // Once we have sent >= 10 errors, probe with tok_approve to verify whether breaker is OPEN
    if (i >= 9) {
      const statsBefore = await httpRequest(`${CONFIG.simulatorUrl}/sim/stats`);
      const probe = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
        method: 'POST',
        headers: gwHeaders(CONFIG.alphaKey, {
          'Idempotency-Key': `e2e-cb-probe-open-${RUN_ID}-${i}`,
        }),
        body: {
          order_reference: `e2e_cb_open_${RUN_ID}_${i}`,
          amount_minor: 5000,
          currency: 'INR',
          capture_method: 'MANUAL',
          payment_token: 'tok_approve',
        },
      });
      if (probe.status === 503) {
        const statsAfter = await httpRequest(`${CONFIG.simulatorUrl}/sim/stats`);
        assert.equal(probe.json?.error?.code, 'acquirer_unavailable');
        assert.equal(
          probe.headers.get('retry-after'),
          String(CONFIG.cbOpenWaitSec),
          `Expected Retry-After: ${CONFIG.cbOpenWaitSec} when circuit breaker is OPEN`
        );
        assert.ok(
          probe.elapsedMs < 250,
          `Expected fast-fail when OPEN (<250ms), took ${probe.elapsedMs.toFixed(1)}ms`
        );
        assert.equal(
          statsAfter.json?.total_transactions,
          statsBefore.json?.total_transactions,
          'OPEN circuit breaker must not forward requests to simulator'
        );
        tripped = true;
        break;
      }
    }
  }
  assert.ok(tripped, 'Circuit breaker failed to trip to OPEN after repeated tok_error_500 calls');

  // Wait for OPEN -> HALF_OPEN cooldown
  await sleep((CONFIG.cbOpenWaitSec + 1.5) * 1000);

  // Send CB_HALF_OPEN_CALLS healthy probes with tok_approve -> transitions HALF_OPEN -> CLOSED
  for (let i = 0; i < CONFIG.cbHalfOpenCalls; i += 1) {
    const probe = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
      method: 'POST',
      headers: gwHeaders(CONFIG.alphaKey, {
        'Idempotency-Key': `e2e-cb-ho-${RUN_ID}-${i}`,
      }),
      body: {
        order_reference: `e2e_cb_ho_${RUN_ID}_${i}`,
        amount_minor: 5000,
        currency: 'INR',
        capture_method: 'MANUAL',
        payment_token: 'tok_approve',
      },
    });
    assert.equal(
      probe.status,
      201,
      `HALF_OPEN probe ${i} expected 201, got ${probe.status}: ${probe.text}`
    );
  }

  // Confirm CLOSED state accepts normal traffic and metric reports closed=1
  const closedCheck = await httpRequest(`${CONFIG.gatewayUrl}/v1/payments`, {
    method: 'POST',
    headers: gwHeaders(CONFIG.alphaKey, {
      'Idempotency-Key': `e2e-cb-closed-${RUN_ID}`,
    }),
    body: {
      order_reference: `e2e_cb_closed_${RUN_ID}`,
      amount_minor: 5000,
      currency: 'INR',
      capture_method: 'MANUAL',
      payment_token: 'tok_approve',
    },
  });
  assert.equal(closedCheck.status, 201);

  const metricsRes = await httpRequest(`${CONFIG.coreApiUrl}/metrics`);
  assert.equal(metricsRes.status, 200);
  assert.ok(
    metricsRes.text.includes('paystream_circuitbreaker_state'),
    'Expected paystream_circuitbreaker_state metric in /metrics output'
  );
  assert.match(
    metricsRes.text,
    /paystream_circuitbreaker_state\{[^}]*state="closed"[^}]*\}\s+1(\.0+)?/,
    'Expected paystream_circuitbreaker_state{state="closed"} == 1 after recovery'
  );
}

async function testGlobalLedgerBalance() {
  const rows = queryPsql(`
    SELECT currency,
           COALESCE(SUM(CASE WHEN direction = 'D' THEN amount_minor ELSE 0 END), 0) AS debits,
           COALESCE(SUM(CASE WHEN direction = 'C' THEN amount_minor ELSE 0 END), 0) AS credits,
           COALESCE(SUM(CASE WHEN direction = 'D' THEN amount_minor ELSE -amount_minor END), 0) AS imbalance
    FROM ledger_entries
    GROUP BY currency
    ORDER BY currency;
  `);

  assert.ok(rows.length >= 1, 'Expected at least 1 currency in ledger_entries');
  for (const [currency, debitsStr, creditsStr, imbalanceStr] of rows) {
    const debits = BigInt(debitsStr);
    const credits = BigInt(creditsStr);
    const imbalance = BigInt(imbalanceStr);
    assert.ok(debits > 0n, `Expected positive debit volume for ${currency}`);
    assert.equal(
      imbalance,
      0n,
      `Ledger imbalance for ${currency}: debits=${debits}, credits=${credits}, imbalance=${imbalance}`
    );
  }
}

// ==================== Runner ====================

async function main() {
  const suiteStart = performance.now();
  console.log(`PayStream Black-Box E2E Verification Suite (run_id=${RUN_ID}, date=${TODAY_UTC})`);
  console.log(`Targets: gateway=${CONFIG.gatewayUrl} core=${CONFIG.coreApiUrl} worker=${CONFIG.coreWorkerUrl} sim=${CONFIG.simulatorUrl}`);

  await resetSimulator();

  const tests = [
    ['1. Health & Readiness (/healthz, /readyz, /metrics)', testHealthAndReadiness],
    ['2. Idempotency Storm (100x), Reuse Guard (422) & Cache Flush Replay', testIdempotencyStormMismatchAndCacheFlush],
    ['3. Rate Limiter Burst Enforcement (429 + Retry-After)', testRateLimiterBurst],
    ['4. Concurrent Capture Race (50x) & Refund Ceiling (100x) + Cache Invalidation', testConcurrentCaptureAndRefundCeiling],
    ['5. Ambiguous Timeout Inquiry Recovery (tok_timeout_after -> AUTHORIZED)', testTimeoutRecovery],
    ['6. Webhooks (HMAC, Tamper/Stale, SSRF Zero-Connect Block, Replay)', testWebhooksHmacSsrfAndReplay],
    ['7. T+1 Settlement Idempotency', testSettlementIdempotency],
    ['8. 3-Way Reconciliation (All 6 Break Types, Idempotency & Adjustment)', testThreeWayReconciliation],
    ['9. Circuit Breaker Chaos (CLOSED -> OPEN -> HALF_OPEN -> CLOSED)', testCircuitBreakerChaosAndRecovery],
    ['10. Global Ledger Balance (SUM(D) - SUM(C) == 0)', testGlobalLedgerBalance],
  ];

  let passed = 0;
  let failed = 0;

  for (const [name, fn] of tests) {
    const t0 = performance.now();
    try {
      await fn();
      passed += 1;
      console.log(`[PASS] ${name} (${((performance.now() - t0) / 1000).toFixed(2)}s)`);
    } catch (err) {
      failed += 1;
      console.error(`[FAIL] ${name} (${((performance.now() - t0) / 1000).toFixed(2)}s)`);
      console.error(err instanceof Error ? err.stack || err.message : String(err));
    }
  }

  const totalSec = ((performance.now() - suiteStart) / 1000).toFixed(2);
  console.log(`\nSummary: ${passed}/${tests.length} passed, ${failed} failed in ${totalSec}s`);
  if (failed > 0) {
    process.exitCode = 1;
  }
}

await main();
