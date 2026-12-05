import { forwardJsonRequest, type DownstreamResponse } from '../clients/httpClient.js';
import type { RedisGatewayClient } from '../clients/redisClient.js';
import type { Logger } from '../telemetry/logger.js';
import type { GatewayMetrics } from '../telemetry/metrics.js';

export interface CachedPaymentResult {
  status: number;
  body: unknown;
  headers: Record<string, string>;
  cacheHit: boolean;
}

export class PaymentStatusCache {
  private readonly inFlight = new Map<string, Promise<DownstreamResponse>>();

  constructor(
    private readonly redis: RedisGatewayClient,
    private readonly metrics: GatewayMetrics,
    private readonly logger: Logger,
    private readonly coreBaseUrl: string,
    private readonly coreTimeoutMs: number,
    private readonly baseTtlSec: number
  ) {}

  async getPayment(
    merchantId: string,
    paymentId: string,
    requestId: string,
    traceparent: string
  ): Promise<CachedPaymentResult> {
    const cacheKey = `pay:v1:${merchantId}:${paymentId}`;

    if (this.redis.isAvailable()) {
      try {
        const cached = await this.redis.hgetall(cacheKey);
        if (cached && typeof cached.payload === 'string' && cached.payload.length > 0) {
          const parsed = JSON.parse(cached.payload) as unknown;
          this.metrics.statusCacheTotal.inc({ outcome: 'hit' });
          return {
            status: 200,
            body: parsed,
            headers: {},
            cacheHit: true,
          };
        }
      } catch (err) {
        this.logger.warn('redis_status_cache_read_failed', {
          request_id: requestId,
          merchant_id: merchantId,
          payment_id: paymentId,
          error: err instanceof Error ? err.message : String(err),
        });
      }
    }

    this.metrics.statusCacheTotal.inc({ outcome: 'miss' });

    const flightKey = `${merchantId}:${paymentId}`;
    let flightPromise = this.inFlight.get(flightKey);
    if (!flightPromise) {
      flightPromise = (async () => {
        const resp = await forwardJsonRequest({
          method: 'GET',
          url: `${this.coreBaseUrl}/internal/v1/payments/${encodeURIComponent(paymentId)}`,
          headers: {
            'X-Merchant-Id': merchantId,
            'X-Request-Id': requestId,
            traceparent,
          },
          timeoutMs: this.coreTimeoutMs,
          target: 'core',
        });

        if (resp.status === 200 && resp.body && typeof resp.body === 'object') {
          await this.setIfNewer(merchantId, paymentId, resp.body as Record<string, unknown>, requestId);
        }

        return resp;
      })().finally(() => {
        this.inFlight.delete(flightKey);
      });

      this.inFlight.set(flightKey, flightPromise);
    }

    const downstream = await flightPromise;
    return {
      status: downstream.status,
      body: downstream.body,
      headers: downstream.headers,
      cacheHit: false,
    };
  }

  async setIfNewer(
    merchantId: string,
    paymentId: string,
    paymentBody: Record<string, unknown>,
    requestId?: string
  ): Promise<void> {
    if (!this.redis.isAvailable()) return;
    if (typeof paymentBody.version !== 'number' || !Number.isInteger(paymentBody.version)) return;
    if (paymentBody.status === 'PENDING_ACQUIRER' || paymentBody.status === 'CREATED') return;

    const cacheKey = `pay:v1:${merchantId}:${paymentId}`;
    const ttl = this.baseTtlSec + Math.floor(Math.random() * 31);
    try {
      const updated = await this.redis.evalVersionedCacheSet(
        cacheKey,
        paymentBody.version,
        JSON.stringify(paymentBody),
        ttl
      );
      if (updated === 0) {
        this.metrics.statusCacheTotal.inc({ outcome: 'stale_rejected' });
      }
    } catch (err) {
      this.logger.warn('redis_versioned_cache_write_failed', {
        request_id: requestId ?? null,
        merchant_id: merchantId,
        payment_id: paymentId,
        error: err instanceof Error ? err.message : String(err),
      });
    }
  }

  async invalidate(merchantId: string, paymentId: string, requestId?: string): Promise<void> {
    if (!this.redis.isAvailable()) return;
    const cacheKey = `pay:v1:${merchantId}:${paymentId}`;
    try {
      await this.redis.del(cacheKey);
    } catch (err) {
      this.logger.warn('redis_status_cache_invalidate_failed', {
        request_id: requestId ?? null,
        merchant_id: merchantId,
        payment_id: paymentId,
        error: err instanceof Error ? err.message : String(err),
      });
    }
  }
}
