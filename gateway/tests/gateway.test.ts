import crypto from 'node:crypto';
import http from 'node:http';
import request from 'supertest';
import { afterAll, beforeAll, beforeEach, describe, expect, it } from 'vitest';
import { createGatewayApp, type GatewayAppContext } from '../src/app.js';
import { PaymentStatusCache } from '../src/cache/paymentCache.js';
import { InMemoryRedisGatewayClient, type RedisGatewayClient } from '../src/clients/redisClient.js';
import { createLogger } from '../src/telemetry/logger.js';
import { createGatewayMetrics } from '../src/telemetry/metrics.js';
import { canonicalJson, computeCanonicalRequestHash } from '../src/utils/canonicalHash.js';

const TEST_API_KEY = 'sk_test_m01_alpha_secret_12345';
const TEST_KEY_HASH = crypto.createHash('sha256').update(TEST_API_KEY, 'utf8').digest('hex');
const TEST_MERCHANT_ID = '01900000-0000-7000-8000-000000000001';
const TEST_PAYMENT_ID = '01900000-0000-7000-8000-000000000111';

interface MockCoreState {
  burstCapacity: number;
  rateLimitRps: number;
  paymentVersion: number;
  paymentStatus: string;
  getPaymentCalls: number;
  postPaymentCalls: number;
  refundCalls: number;
  idempotencyStore: Map<string, { hash: string; status: number; body: unknown }>;
}

function readJsonBody(req: http.IncomingMessage): Promise<Record<string, unknown>> {
  return new Promise((resolve) => {
    const chunks: Buffer[] = [];
    req.on('data', (c: Buffer) => chunks.push(c));
    req.on('end', () => {
      const text = Buffer.concat(chunks).toString('utf8');
      if (!text) {
        resolve({});
        return;
      }
      try {
        resolve(JSON.parse(text) as Record<string, unknown>);
      } catch {
        resolve({});
      }
    });
  });
}

function startMockCore(state: MockCoreState): Promise<{ url: string; close: () => Promise<void> }> {
  return new Promise((resolve, reject) => {
    const server = http.createServer(async (req, res) => {
      const url = new URL(req.url ?? '/', 'http://127.0.0.1');
      if (req.method === 'GET' && url.pathname === '/internal/v1/auth/keys/lookup') {
        res.writeHead(200, { 'Content-Type': 'application/json' });
        res.end(
          JSON.stringify({
            api_key_id: '01900000-0000-7000-8000-0000000000a1',
            merchant_id: TEST_MERCHANT_ID,
            key_prefix: 'sk_test_m01',
            key_hash: TEST_KEY_HASH,
            mode: 'TEST',
            rate_limit_rps: state.rateLimitRps,
            burst_capacity: state.burstCapacity,
            fee_bps: 200,
            revoked_at: null,
          })
        );
        return;
      }

      if (req.method === 'GET' && url.pathname === '/metrics') {
        res.writeHead(200, { 'Content-Type': 'text/plain; version=0.0.4' });
        res.end(
          [
            'paystream_circuitbreaker_state{name="acquirer",state="closed"} 0',
            'paystream_circuitbreaker_state{name="acquirer",state="open"} 1',
            'paystream_circuitbreaker_state{name="acquirer",state="half_open"} 0',
            'paystream_ledger_imbalance_minor{currency="INR"} 0',
            'paystream_outbox_oldest_unpublished_seconds 2.5',
          ].join('\n')
        );
        return;
      }

      if (req.method === 'GET' && url.pathname === '/internal/v1/payments') {
        res.writeHead(200, { 'Content-Type': 'application/json' });
        res.end(JSON.stringify({ data: [], next_cursor: null, has_more: false }));
        return;
      }

      if (req.method === 'POST' && url.pathname === '/internal/v1/payments') {
        state.postPaymentCalls += 1;
        const body = await readJsonBody(req);
        const idemKey = String(req.headers['x-idempotency-key'] ?? '');
        const reqHash = String(req.headers['x-request-hash'] ?? '');
        const existing = state.idempotencyStore.get(idemKey);
        if (existing) {
          if (existing.hash !== reqHash) {
            res.writeHead(422, { 'Content-Type': 'application/json', 'X-Idempotent-Replay': 'false' });
            res.end(
              JSON.stringify({
                error: {
                  type: 'invalid_request',
                  code: 'idempotency_key_reuse',
                  message: 'Idempotency-Key reused with different payload.',
                  request_id: 'req_core_reuse',
                },
              })
            );
            return;
          }
          res.writeHead(existing.status, { 'Content-Type': 'application/json', 'X-Idempotent-Replay': 'true' });
          res.end(JSON.stringify(existing.body));
          return;
        }
        const isTimeoutAfter = body.payment_token === 'tok_timeout_after';
        const statusCode = isTimeoutAfter ? 202 : 201;
        const created = {
          id: TEST_PAYMENT_ID,
          merchant_id: TEST_MERCHANT_ID,
          order_reference: body.order_reference ?? 'ord_1',
          amount_minor: body.amount_minor ?? 10000,
          captured_minor: 0,
          refunded_minor: 0,
          currency: body.currency ?? 'INR',
          capture_method: body.capture_method ?? 'MANUAL',
          status: isTimeoutAfter ? 'PENDING_ACQUIRER' : 'AUTHORIZED',
          acquirer_ref: 'acq_1',
          version: isTimeoutAfter ? 0 : 1,
          created_at: '2026-12-04T00:00:00Z',
          updated_at: '2026-12-04T00:00:00Z',
        };
        state.paymentStatus = created.status;
        state.paymentVersion = created.version;
        state.idempotencyStore.set(idemKey, { hash: reqHash, status: statusCode, body: created });
        res.writeHead(statusCode, { 'Content-Type': 'application/json', 'X-Idempotent-Replay': 'false' });
        res.end(JSON.stringify(created));
        return;
      }

      if (req.method === 'GET' && url.pathname === `/internal/v1/payments/${TEST_PAYMENT_ID}`) {
        state.getPaymentCalls += 1;
        res.writeHead(200, { 'Content-Type': 'application/json' });
        res.end(
          JSON.stringify({
            id: TEST_PAYMENT_ID,
            merchant_id: TEST_MERCHANT_ID,
            order_reference: 'ord_1',
            amount_minor: 10000,
            captured_minor: 10000,
            refunded_minor: state.paymentStatus === 'REFUNDED' ? 10000 : 0,
            currency: 'INR',
            capture_method: 'MANUAL',
            status: state.paymentStatus,
            acquirer_ref: 'acq_1',
            version: state.paymentVersion,
            created_at: '2026-12-04T00:00:00Z',
            updated_at: '2026-12-04T00:00:00Z',
          })
        );
        return;
      }

      if (req.method === 'POST' && url.pathname === `/internal/v1/payments/${TEST_PAYMENT_ID}/refunds`) {
        state.refundCalls += 1;
        const body = await readJsonBody(req);
        if (Number(body.amount_minor) > 10000) {
          res.writeHead(422, { 'Content-Type': 'application/json', 'X-Idempotent-Replay': 'false' });
          res.end(
            JSON.stringify({
              error: {
                type: 'invalid_request',
                code: 'amount_exceeds_limit',
                message: 'Refund exceeds remaining captured amount.',
                request_id: 'req_core_limit',
              },
            })
          );
          return;
        }
        state.paymentStatus = 'REFUNDED';
        state.paymentVersion += 1;
        res.writeHead(201, { 'Content-Type': 'application/json' });
        res.end(
          JSON.stringify({
            id: '01900000-0000-7000-8000-000000000222',
            payment_id: TEST_PAYMENT_ID,
            merchant_id: TEST_MERCHANT_ID,
            amount_minor: 10000,
            currency: 'INR',
            status: 'SUCCEEDED',
            acquirer_ref: 'rf_1',
            created_at: '2026-12-04T00:01:00Z',
          })
        );
        return;
      }

      res.writeHead(404, { 'Content-Type': 'application/json' });
      res.end(JSON.stringify({ error: { type: 'invalid_request', code: 'resource_not_found', message: 'not found', request_id: 'req_1' } }));
    });

    server.on('error', reject);
    server.listen(0, '127.0.0.1', () => {
      const addr = server.address();
      if (!addr || typeof addr === 'string') {
        reject(new Error('Failed to bind mock core'));
        return;
      }
      resolve({
        url: `http://127.0.0.1:${addr.port}`,
        close: () => new Promise<void>((r) => server.close(() => r())),
      });
    });
  });
}

describe('canonicalHash', () => {
  it('produces identical hashes regardless of key ordering and ignores undefined fields', () => {
    const a = { b: 2, a: { y: 'hello', x: [3, 1, 2], z: undefined } };
    const b = { a: { x: [3, 1, 2], y: 'hello' }, b: 2 };

    expect(canonicalJson(a)).toBe('{"a":{"x":[3,1,2],"y":"hello"},"b":2}');
    expect(computeCanonicalRequestHash('post', '/v1/payments', a)).toBe(
      computeCanonicalRequestHash('POST', '/v1/payments', b)
    );
    expect(computeCanonicalRequestHash('POST', '/v1/payments', a)).not.toBe(
      computeCanonicalRequestHash('POST', '/v1/payments/123/capture', a)
    );
  });
});

describe('InMemoryRedisGatewayClient & versioned cache', () => {
  it('rejects stale versioned cache writes (version=2 not overwritten by version=1)', async () => {
    const redis = new InMemoryRedisGatewayClient();
    const metrics = createGatewayMetrics({ collectDefaults: false });
    const logger = createLogger();
    const cache = new PaymentStatusCache(redis, metrics, logger, 'http://127.0.0.1:1', 500, 300);

    await cache.setIfNewer(TEST_MERCHANT_ID, TEST_PAYMENT_ID, {
      id: TEST_PAYMENT_ID,
      status: 'CAPTURED',
      version: 2,
    });

    await cache.setIfNewer(TEST_MERCHANT_ID, TEST_PAYMENT_ID, {
      id: TEST_PAYMENT_ID,
      status: 'AUTHORIZED',
      version: 1,
    });

    const cached = await cache.getPayment(TEST_MERCHANT_ID, TEST_PAYMENT_ID, 'req_test', '00-abc-def-01');
    expect(cached.cacheHit).toBe(true);
    expect((cached.body as { version: number; status: string }).version).toBe(2);
    expect((cached.body as { version: number; status: string }).status).toBe('CAPTURED');

    await redis.close();
  });

  it('supports SET NX EX, GET, DEL, and flushAll', async () => {
    const redis = new InMemoryRedisGatewayClient();
    expect(await redis.setNxEx('k1', 'v1', 60)).toBe(true);
    expect(await redis.setNxEx('k1', 'v2', 60)).toBe(false);
    expect(await redis.get('k1')).toBe('v1');
    await redis.flushAll();
    expect(await redis.get('k1')).toBeNull();
    expect(await redis.setNxEx('k1', 'v2', 60)).toBe(true);
    await redis.del('k1');
    expect(await redis.get('k1')).toBeNull();
    await redis.close();
  });
});

describe('Gateway integration with InMemoryRedisGatewayClient & fallback', () => {
  const mockState: MockCoreState = {
    burstCapacity: 3,
    rateLimitRps: 1,
    paymentVersion: 2,
    paymentStatus: 'CAPTURED',
    getPaymentCalls: 0,
    postPaymentCalls: 0,
    refundCalls: 0,
    idempotencyStore: new Map(),
  };
  let mockCore: { url: string; close: () => Promise<void> };
  let gw: GatewayAppContext;

  beforeAll(async () => {
    mockCore = await startMockCore(mockState);
  });

  afterAll(async () => {
    await mockCore.close();
  });

  beforeEach(async () => {
    mockState.burstCapacity = 3;
    mockState.rateLimitRps = 1;
    mockState.paymentVersion = 2;
    mockState.paymentStatus = 'CAPTURED';
    mockState.getPaymentCalls = 0;
    mockState.postPaymentCalls = 0;
    mockState.refundCalls = 0;
    mockState.idempotencyStore.clear();

    if (gw) {
      await gw.close();
    }
    gw = createGatewayApp({
      config: {
        coreBaseUrl: mockCore.url,
        redisUrl: undefined,
      },
      collectDefaultMetrics: false,
    });
  });

  it('enforces full burst_capacity with InMemoryRedisGatewayClient and returns 429 + Retry-After', async () => {
    expect(gw.redis).toBeInstanceOf(InMemoryRedisGatewayClient);
    expect(gw.redis.isAvailable()).toBe(true);

    for (let i = 0; i < 3; i += 1) {
      const res = await request(gw.app)
        .get('/v1/payments')
        .set('Authorization', `Bearer ${TEST_API_KEY}`);
      expect(res.status).toBe(200);
      expect(res.headers['x-ratelimit-limit']).toBe('3');
      expect(res.headers['x-ratelimit-remaining']).toBe(String(2 - i));
    }

    const denied = await request(gw.app)
      .get('/v1/payments')
      .set('Authorization', `Bearer ${TEST_API_KEY}`);
    expect(denied.status).toBe(429);
    expect(denied.headers['retry-after']).toBeDefined();
    expect(Number(denied.headers['retry-after'])).toBeGreaterThanOrEqual(1);
    expect(denied.body.error.code).toBe('rate_limited');

    // Dev cache flush restores capacity
    await gw.redis.flushAll();
    const afterFlush = await request(gw.app)
      .get('/v1/payments')
      .set('Authorization', `Bearer ${TEST_API_KEY}`);
    expect(afterFlush.status).toBe(200);
  });

  it('invalidates cached payment on 201 from POST /v1/payments/:id/refunds', async () => {
    mockState.burstCapacity = 20;

    // 1st GET -> MISS (populates version=2 CAPTURED)
    const first = await request(gw.app)
      .get(`/v1/payments/${TEST_PAYMENT_ID}`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`);
    expect(first.status).toBe(200);
    expect(first.headers['x-cache']).toBe('MISS');
    expect(first.body.status).toBe('CAPTURED');
    expect(mockState.getPaymentCalls).toBe(1);

    // 2nd GET -> HIT
    const second = await request(gw.app)
      .get(`/v1/payments/${TEST_PAYMENT_ID}`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`);
    expect(second.status).toBe(200);
    expect(second.headers['x-cache']).toBe('HIT');
    expect(mockState.getPaymentCalls).toBe(1);

    // Refund -> 201 invalidates cache
    const refundRes = await request(gw.app)
      .post(`/v1/payments/${TEST_PAYMENT_ID}/refunds`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`)
      .set('Idempotency-Key', 'idem_refund_1')
      .send({ amount_minor: 10000, reason: 'customer_request' });
    expect(refundRes.status).toBe(201);

    // Next GET -> MISS & serves fresh REFUNDED version=3
    const third = await request(gw.app)
      .get(`/v1/payments/${TEST_PAYMENT_ID}`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`);
    expect(third.status).toBe(200);
    expect(third.headers['x-cache']).toBe('MISS');
    expect(third.body.status).toBe('REFUNDED');
    expect(third.body.version).toBe(3);
    expect(mockState.getPaymentCalls).toBe(2);
  });

  it('engages 50%-capacity in-process rate-limit fallback when Redis errors/disconnects', async () => {
    mockState.burstCapacity = 10;
    mockState.rateLimitRps = 1;

    const failingRedis: RedisGatewayClient = {
      isAvailable: () => true,
      evalTokenBucket: async () => {
        throw new Error('ECONNRESET: Redis connection lost');
      },
      evalVersionedCacheSet: async () => {
        throw new Error('ECONNRESET');
      },
      hgetall: async () => {
        throw new Error('ECONNRESET');
      },
      setNxEx: async () => {
        throw new Error('ECONNRESET');
      },
      setEx: async () => {
        throw new Error('ECONNRESET');
      },
      get: async () => {
        throw new Error('ECONNRESET');
      },
      del: async () => {
        throw new Error('ECONNRESET');
      },
      flushAll: async () => {},
      ping: async () => false,
      close: async () => {},
    };

    const fallbackGw = createGatewayApp({
      config: {
        coreBaseUrl: mockCore.url,
        redisUrl: 'redis://127.0.0.1:6379',
      },
      redisClient: failingRedis,
      collectDefaultMetrics: false,
    });

    try {
      // 50% of burstCapacity=10 -> 5 allowed
      for (let i = 0; i < 5; i += 1) {
        const res = await request(fallbackGw.app)
          .get('/v1/payments')
          .set('Authorization', `Bearer ${TEST_API_KEY}`);
        expect(res.status).toBe(200);
        expect(res.headers['x-ratelimit-limit']).toBe('5');
      }

      const sixth = await request(fallbackGw.app)
        .get('/v1/payments')
        .set('Authorization', `Bearer ${TEST_API_KEY}`);
      expect(sixth.status).toBe(429);
      expect(sixth.headers['retry-after']).toBeDefined();
      expect(sixth.body.error.code).toBe('rate_limited');
    } finally {
      await fallbackGw.close();
    }
  });

  it('does not poison Tier-1 cache on 422 idempotency_key_reuse after Redis flush, while caching 422 amount_exceeds_limit', async () => {
    mockState.burstCapacity = 50;
    const payloadP1 = {
      order_reference: 'ord_reuse_guard',
      amount_minor: 10000,
      currency: 'INR',
      capture_method: 'MANUAL',
      payment_token: 'tok_approve',
    };
    const payloadP2 = {
      ...payloadP1,
      amount_minor: 20000,
    };

    // 1. Create original payment with K1 + P1
    const first = await request(gw.app)
      .post('/v1/payments')
      .set('Authorization', `Bearer ${TEST_API_KEY}`)
      .set('Idempotency-Key', 'K1_poison_test')
      .send(payloadP1);
    expect(first.status).toBe(201);
    expect(mockState.postPaymentCalls).toBe(1);

    // 2. Flush Tier-1 Redis cache so Postgres Tier-2 holds K1 -> P1
    await gw.redis.flushAll();

    // 3. Send K1 with mismatched payload P2 -> Core returns 422 idempotency_key_reuse;
    //    Gateway MUST delete Tier-1 key rather than caching P2's hash as COMPLETED.
    const mismatch = await request(gw.app)
      .post('/v1/payments')
      .set('Authorization', `Bearer ${TEST_API_KEY}`)
      .set('Idempotency-Key', 'K1_poison_test')
      .send(payloadP2);
    expect(mismatch.status).toBe(422);
    expect(mismatch.body.error.code).toBe('idempotency_key_reuse');
    expect(mockState.postPaymentCalls).toBe(2);
    expect(await gw.redis.get(`idem:${TEST_MERCHANT_ID}:K1_poison_test`)).toBeNull();

    // 4. Retry original payload P1 with K1 -> forwards to Core and replays 201 cleanly
    const retryP1 = await request(gw.app)
      .post('/v1/payments')
      .set('Authorization', `Bearer ${TEST_API_KEY}`)
      .set('Idempotency-Key', 'K1_poison_test')
      .send(payloadP1);
    expect(retryP1.status).toBe(201);
    expect(retryP1.headers['x-idempotent-replay']).toBe('true');
    expect(retryP1.body.id).toBe(TEST_PAYMENT_ID);
    expect(mockState.postPaymentCalls).toBe(3);

    // 5. Contrast: 422 amount_exceeds_limit IS cached as COMPLETED in Tier-1 Redis
    const limit1 = await request(gw.app)
      .post(`/v1/payments/${TEST_PAYMENT_ID}/refunds`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`)
      .set('Idempotency-Key', 'K2_amount_limit')
      .send({ amount_minor: 99999, reason: 'too_much' });
    expect(limit1.status).toBe(422);
    expect(limit1.body.error.code).toBe('amount_exceeds_limit');
    expect(mockState.refundCalls).toBe(1);

    const limit2 = await request(gw.app)
      .post(`/v1/payments/${TEST_PAYMENT_ID}/refunds`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`)
      .set('Idempotency-Key', 'K2_amount_limit')
      .send({ amount_minor: 99999, reason: 'too_much' });
    expect(limit2.status).toBe(422);
    expect(limit2.headers['x-idempotent-replay']).toBe('true');
    expect(limit2.body.error.code).toBe('amount_exceeds_limit');
    expect(mockState.refundCalls).toBe(1);
  });

  it('does not cache transient PENDING_ACQUIRER or CREATED statuses, allowing polling to observe out-of-band AUTHORIZED resolution and then caching AUTHORIZED', async () => {
    mockState.burstCapacity = 50;

    // Unit guard check on PaymentStatusCache.setIfNewer
    const directCache = new PaymentStatusCache(
      gw.redis,
      gw.metrics,
      gw.logger,
      mockCore.url,
      500,
      300
    );
    await directCache.setIfNewer(TEST_MERCHANT_ID, TEST_PAYMENT_ID, {
      id: TEST_PAYMENT_ID,
      status: 'CREATED',
      version: 0,
    });
    await directCache.setIfNewer(TEST_MERCHANT_ID, TEST_PAYMENT_ID, {
      id: TEST_PAYMENT_ID,
      status: 'PENDING_ACQUIRER',
      version: 0,
    });
    expect(await gw.redis.hgetall(`pay:v1:${TEST_MERCHANT_ID}:${TEST_PAYMENT_ID}`)).toEqual({});

    // 1. POST /v1/payments with tok_timeout_after -> 202 PENDING_ACQUIRER (must NOT populate cache)
    const createRes = await request(gw.app)
      .post('/v1/payments')
      .set('Authorization', `Bearer ${TEST_API_KEY}`)
      .set('Idempotency-Key', 'K_timeout_no_cache')
      .send({
        order_reference: 'ord_timeout_no_cache',
        amount_minor: 10000,
        currency: 'INR',
        capture_method: 'MANUAL',
        payment_token: 'tok_timeout_after',
      });
    expect(createRes.status).toBe(202);
    expect(createRes.body.status).toBe('PENDING_ACQUIRER');
    expect(await gw.redis.hgetall(`pay:v1:${TEST_MERCHANT_ID}:${TEST_PAYMENT_ID}`)).toEqual({});

    // 2. Poll GET while still PENDING_ACQUIRER -> X-Cache: MISS, still does NOT populate cache
    const pollPending = await request(gw.app)
      .get(`/v1/payments/${TEST_PAYMENT_ID}`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`);
    expect(pollPending.status).toBe(200);
    expect(pollPending.headers['x-cache']).toBe('MISS');
    expect(pollPending.body.status).toBe('PENDING_ACQUIRER');
    expect(mockState.getPaymentCalls).toBe(1);
    expect(await gw.redis.hgetall(`pay:v1:${TEST_MERCHANT_ID}:${TEST_PAYMENT_ID}`)).toEqual({});

    // 3. Simulate out-of-band core-worker inquiry resolution -> AUTHORIZED (version=1)
    mockState.paymentStatus = 'AUTHORIZED';
    mockState.paymentVersion = 1;

    // 4. Next GET passes through to Core, observes AUTHORIZED, and populates cache
    const pollAuthorized = await request(gw.app)
      .get(`/v1/payments/${TEST_PAYMENT_ID}`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`);
    expect(pollAuthorized.status).toBe(200);
    expect(pollAuthorized.headers['x-cache']).toBe('MISS');
    expect(pollAuthorized.body.status).toBe('AUTHORIZED');
    expect(pollAuthorized.body.version).toBe(1);
    expect(mockState.getPaymentCalls).toBe(2);

    // 5. Subsequent GET hits versioned cache
    const cachedAuthorized = await request(gw.app)
      .get(`/v1/payments/${TEST_PAYMENT_ID}`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`);
    expect(cachedAuthorized.status).toBe(200);
    expect(cachedAuthorized.headers['x-cache']).toBe('HIT');
    expect(cachedAuthorized.body.status).toBe('AUTHORIZED');
    expect(cachedAuthorized.body.version).toBe(1);
    expect(mockState.getPaymentCalls).toBe(2);
  });

  it('aggregates live core circuit breaker, ledger imbalance, and cache hit ratio via GET /v1/dev/telemetry', async () => {
    mockState.burstCapacity = 50;

    // Trigger 1 cache miss + 1 cache hit first
    await request(gw.app)
      .get(`/v1/payments/${TEST_PAYMENT_ID}`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`);
    await request(gw.app)
      .get(`/v1/payments/${TEST_PAYMENT_ID}`)
      .set('Authorization', `Bearer ${TEST_API_KEY}`);

    const gwWithWorker = createGatewayApp({
      config: {
        coreBaseUrl: mockCore.url,
        coreWorkerBaseUrl: mockCore.url,
        redisUrl: undefined,
      },
      metrics: gw.metrics,
      collectDefaultMetrics: false,
    });
    try {
      const res = await request(gwWithWorker.app)
        .get('/v1/dev/telemetry')
        .set('Authorization', `Bearer ${TEST_API_KEY}`);
      expect(res.status).toBe(200);
      expect(res.body.circuit_breaker_state).toBe('OPEN');
      expect(res.body.ledger_imbalance_minor).toBe(0);
      expect(res.body.outbox_lag_seconds).toBe(2.5);
      expect(res.body.cache_hits).toBe(1);
      expect(res.body.cache_misses).toBe(1);
      expect(res.body.cache_hit_ratio_pct).toBe(50);
    } finally {
      await gwWithWorker.close();
    }
  });
});
