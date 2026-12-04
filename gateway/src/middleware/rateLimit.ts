import type { NextFunction, Request, Response } from 'express';
import type { RedisGatewayClient } from '../clients/redisClient.js';
import type { Logger } from '../telemetry/logger.js';
import type { GatewayMetrics } from '../telemetry/metrics.js';
import { sendError } from '../utils/errors.js';

interface LocalBucketState {
  tokens: number;
  lastMs: number;
}

export class RateLimitMiddleware {
  private readonly localBuckets = new Map<string, LocalBucketState>();
  private readonly maxLocalBuckets = 50_000;
  private lastWarnLogMs = 0;

  constructor(
    private readonly redis: RedisGatewayClient,
    private readonly metrics: GatewayMetrics,
    private readonly logger: Logger
  ) {}

  private consumeLocalFallback(
    apiKeyId: string,
    burstCapacity: number,
    rateLimitRps: number
  ): { allowed: boolean; limit: number; remaining: number; retryAfterSec: number } {
    const fallbackCapacity = Math.max(1, Math.floor(burstCapacity / 2));
    const fallbackRate = Math.max(0.5, rateLimitRps / 2);
    const nowMs = Date.now();

    let bucket = this.localBuckets.get(apiKeyId);
    if (!bucket) {
      if (this.localBuckets.size >= this.maxLocalBuckets) {
        const oldestKey = this.localBuckets.keys().next().value;
        if (oldestKey !== undefined) {
          this.localBuckets.delete(oldestKey);
        }
      }
      bucket = { tokens: fallbackCapacity, lastMs: nowMs };
    } else {
      const elapsedSec = Math.max(0, (nowMs - bucket.lastMs) / 1000);
      bucket.tokens = Math.min(fallbackCapacity, bucket.tokens + elapsedSec * fallbackRate);
      bucket.lastMs = nowMs;
    }

    let allowed = false;
    let retryAfterSec = 0;
    if (bucket.tokens >= 1) {
      bucket.tokens -= 1;
      allowed = true;
    } else {
      retryAfterSec = Math.max(1, Math.ceil((1 - bucket.tokens) / fallbackRate));
    }

    this.localBuckets.set(apiKeyId, bucket);
    return {
      allowed,
      limit: fallbackCapacity,
      remaining: Math.max(0, Math.floor(bucket.tokens)),
      retryAfterSec,
    };
  }

  middleware() {
    return async (req: Request, res: Response, next: NextFunction): Promise<void> => {
      const auth = req.auth;
      if (!auth) {
        sendError(res, 401, 'authentication_error', 'unauthenticated', 'Missing auth context.', req.requestId);
        return;
      }

      if (this.redis.isAvailable()) {
        try {
          const result = await this.redis.evalTokenBucket(
            `rl:${auth.apiKeyId}`,
            auth.burstCapacity,
            auth.rateLimitRps,
            1
          );

          this.metrics.redisFallbackActive.set(0);
          res.setHeader('X-RateLimit-Limit', String(auth.burstCapacity));
          res.setHeader('X-RateLimit-Remaining', String(result.remainingTokens));

          if (result.allowed) {
            this.metrics.rateLimitDecisionsTotal.inc({ decision: 'allowed' });
            next();
            return;
          }

          const retryAfterSec = Math.max(1, Math.ceil(result.retryAfterMs / 1000));
          res.setHeader('Retry-After', String(retryAfterSec));
          this.metrics.rateLimitDecisionsTotal.inc({ decision: 'denied' });
          this.metrics.rateLimitedTotal.inc({ merchant_id: auth.merchantId, mode: 'redis' });

          sendError(
            res,
            429,
            'rate_limit_error',
            'rate_limited',
            'Rate limit exceeded. Retry after cooldown.',
            req.requestId
          );
          return;
        } catch (err) {
          const now = Date.now();
          if (now - this.lastWarnLogMs > 5000) {
            this.lastWarnLogMs = now;
            this.logger.warn('redis_rate_limit_fallback', {
              request_id: req.requestId,
              trace_id: req.traceId,
              merchant_id: auth.merchantId,
              error: err instanceof Error ? err.message : String(err),
            });
          }
        }
      }

      // In-process 50%-capacity token bucket fallback
      this.metrics.redisFallbackActive.set(1);
      this.metrics.rateLimitDecisionsTotal.inc({ decision: 'fallback' });

      const fallback = this.consumeLocalFallback(auth.apiKeyId, auth.burstCapacity, auth.rateLimitRps);
      res.setHeader('X-RateLimit-Limit', String(fallback.limit));
      res.setHeader('X-RateLimit-Remaining', String(fallback.remaining));

      if (fallback.allowed) {
        next();
        return;
      }

      res.setHeader('Retry-After', String(fallback.retryAfterSec));
      this.metrics.rateLimitDecisionsTotal.inc({ decision: 'denied' });
      this.metrics.rateLimitedTotal.inc({ merchant_id: auth.merchantId, mode: 'fallback' });

      sendError(
        res,
        429,
        'rate_limit_error',
        'rate_limited',
        'Rate limit exceeded (local fallback). Retry after cooldown.',
        req.requestId
      );
    };
  }
}
