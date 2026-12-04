import type { NextFunction, Request, Response } from 'express';
import type { RedisGatewayClient } from '../clients/redisClient.js';
import type { Logger } from '../telemetry/logger.js';
import type { GatewayMetrics } from '../telemetry/metrics.js';
import { computeCanonicalRequestHash } from '../utils/canonicalHash.js';
import { sendError } from '../utils/errors.js';

interface StoredIdempotencyRecord {
  state: 'IN_PROGRESS' | 'COMPLETED';
  hash: string;
  status?: number;
  body?: unknown;
}

const IN_PROGRESS_TTL_SEC = 30;
const COMPLETED_TTL_SEC = 86_400;

export class IdempotencyMiddleware {
  constructor(
    private readonly redis: RedisGatewayClient,
    private readonly metrics: GatewayMetrics,
    private readonly logger: Logger
  ) {}

  middleware() {
    return async (req: Request, res: Response, next: NextFunction): Promise<void> => {
      const auth = req.auth;
      if (!auth) {
        sendError(res, 401, 'authentication_error', 'unauthenticated', 'Missing auth context.', req.requestId);
        return;
      }

      const rawKey = req.header('idempotency-key');
      if (typeof rawKey !== 'string' || rawKey.trim().length < 1 || rawKey.length > 128) {
        sendError(
          res,
          400,
          'invalid_request',
          'validation_failed',
          'Idempotency-Key header is required (1..128 characters).',
          req.requestId
        );
        return;
      }

      const key = rawKey;
      const fullPath = `${req.baseUrl}${req.path}`;
      const requestHash = computeCanonicalRequestHash(req.method, fullPath, req.body ?? {});

      req.idempotencyKey = key;
      req.requestHash = requestHash;

      if (!this.redis.isAvailable()) {
        // Gracefully bypass Tier-1 Redis idempotency; Core Postgres Tier-2 remains authoritative.
        this.metrics.redisFallbackActive.set(1);
        next();
        return;
      }

      const redisKey = `idem:${auth.merchantId}:${key}`;
      const inProgressPayload = JSON.stringify({
        state: 'IN_PROGRESS',
        hash: requestHash,
      } satisfies StoredIdempotencyRecord);

      try {
        const acquired = await this.redis.setNxEx(redisKey, inProgressPayload, IN_PROGRESS_TTL_SEC);
        if (!acquired) {
          const existingRaw = await this.redis.get(redisKey);
          if (existingRaw) {
            const existing = JSON.parse(existingRaw) as StoredIdempotencyRecord;
            if (existing.hash !== requestHash) {
              this.metrics.idempotencyEventsTotal.inc({ outcome: 'mismatch' });
              sendError(
                res,
                422,
                'invalid_request',
                'idempotency_key_reuse',
                'Idempotency-Key was previously used with a different request payload.',
                req.requestId
              );
              return;
            }
            if (existing.state === 'IN_PROGRESS') {
              this.metrics.idempotencyEventsTotal.inc({ outcome: 'in_flight' });
              res.setHeader('Retry-After', '1');
              sendError(
                res,
                409,
                'invalid_request',
                'idempotency_in_progress',
                'A request with this Idempotency-Key is currently in progress.',
                req.requestId
              );
              return;
            }
            if (existing.state === 'COMPLETED' && typeof existing.status === 'number') {
              this.metrics.idempotencyEventsTotal.inc({ outcome: 'replay' });
              res.setHeader('X-Idempotent-Replay', 'true');
              res.status(existing.status).json(existing.body);
              return;
            }
          } else {
            // Key expired cleanly between SET NX and GET; bypass to core Tier-2 safely.
          }
        } else {
          this.metrics.idempotencyEventsTotal.inc({ outcome: 'miss' });
          req.idempotencyFinalizer = async (status: number, body: unknown) => {
            if (!this.redis.isAvailable()) return;
            try {
              const errorCode =
                body && typeof body === 'object' && 'error' in body
                  ? (body as { error?: { code?: unknown } }).error?.code
                  : undefined;
              const isReuseMismatch = status === 422 && errorCode === 'idempotency_key_reuse';

              if (!isReuseMismatch && ((status >= 200 && status < 300) || status === 402 || status === 422)) {
                const completedPayload = JSON.stringify({
                  state: 'COMPLETED',
                  hash: requestHash,
                  status,
                  body,
                } satisfies StoredIdempotencyRecord);
                await this.redis.setEx(redisKey, completedPayload, COMPLETED_TTL_SEC);
              } else {
                await this.redis.del(redisKey);
              }
            } catch (err) {
              this.logger.warn('redis_idempotency_finalize_failed', {
                request_id: req.requestId,
                trace_id: req.traceId,
                merchant_id: auth.merchantId,
                error: err instanceof Error ? err.message : String(err),
              });
            }
          };
        }
      } catch (err) {
        this.metrics.redisFallbackActive.set(1);
        this.logger.warn('redis_idempotency_fallback_to_core', {
          request_id: req.requestId,
          trace_id: req.traceId,
          merchant_id: auth.merchantId,
          error: err instanceof Error ? err.message : String(err),
        });
      }

      next();
    };
  }
}
