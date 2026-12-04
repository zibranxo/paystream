import crypto from 'node:crypto';
import type { NextFunction, Request, Response } from 'express';
import { DownstreamUnavailableError, forwardJsonRequest } from '../clients/httpClient.js';
import type { Logger } from '../telemetry/logger.js';
import type { AuthenticatedMerchant } from '../types/express.js';
import { sendError } from '../utils/errors.js';

export interface ApiKeyLookupRecord {
  api_key_id: string;
  merchant_id: string;
  key_prefix: string;
  key_hash: string;
  mode: 'TEST' | 'LIVE';
  rate_limit_rps: number;
  burst_capacity: number;
  fee_bps: number;
  revoked_at: string | null;
}

interface CachedEntry {
  record: ApiKeyLookupRecord;
  expiresAt: number;
}

export interface AuthMiddlewareOptions {
  coreBaseUrl: string;
  authCacheTtlMs: number;
  coreTimeoutMs: number;
  logger: Logger;
}

export class ApiKeyAuthService {
  private readonly cache = new Map<string, CachedEntry>();
  private readonly inFlightLookups = new Map<string, Promise<ApiKeyLookupRecord | null>>();
  private readonly maxCacheEntries = 10_000;

  constructor(private readonly options: AuthMiddlewareOptions) {}

  clearCache(): void {
    this.cache.clear();
  }

  private async lookupPrefix(keyPrefix: string, requestId: string, traceparent: string): Promise<ApiKeyLookupRecord | null> {
    const now = Date.now();
    const cached = this.cache.get(keyPrefix);
    if (cached && cached.expiresAt > now) {
      return cached.record;
    }
    if (cached) {
      this.cache.delete(keyPrefix);
    }

    const existingFlight = this.inFlightLookups.get(keyPrefix);
    if (existingFlight) {
      return existingFlight;
    }

    const lookupPromise = (async (): Promise<ApiKeyLookupRecord | null> => {
      const url = `${this.options.coreBaseUrl}/internal/v1/auth/keys/lookup?prefix=${encodeURIComponent(keyPrefix)}`;
      const resp = await forwardJsonRequest({
        method: 'GET',
        url,
        headers: {
          'X-Request-Id': requestId,
          traceparent,
        },
        timeoutMs: this.options.coreTimeoutMs,
        target: 'core',
      });

      if (resp.status === 404) {
        return null;
      }
      if (resp.status !== 200 || !resp.body || typeof resp.body !== 'object') {
        throw new DownstreamUnavailableError('core', `Unexpected auth lookup status ${resp.status}`);
      }

      const record = resp.body as ApiKeyLookupRecord;
      if (this.cache.size >= this.maxCacheEntries) {
        const firstKey = this.cache.keys().next().value;
        if (firstKey !== undefined) {
          this.cache.delete(firstKey);
        }
      }
      this.cache.set(keyPrefix, {
        record,
        expiresAt: Date.now() + this.options.authCacheTtlMs,
      });
      return record;
    })();

    this.inFlightLookups.set(keyPrefix, lookupPromise);
    try {
      return await lookupPromise;
    } finally {
      this.inFlightLookups.delete(keyPrefix);
    }
  }

  middleware() {
    return async (req: Request, res: Response, next: NextFunction): Promise<void> => {
      const authHeader = req.header('authorization');
      if (!authHeader || !authHeader.toLowerCase().startsWith('bearer ')) {
        sendError(
          res,
          401,
          'authentication_error',
          'unauthenticated',
          'Missing or invalid Authorization Bearer header.',
          req.requestId
        );
        return;
      }

      const token = authHeader.slice(7).trim();
      if (!token) {
        sendError(
          res,
          401,
          'authentication_error',
          'unauthenticated',
          'Bearer token must not be empty.',
          req.requestId
        );
        return;
      }

      const segments = token.split('_');
      if (segments.length < 3 || !segments[0] || !segments[1] || !segments[2]) {
        sendError(
          res,
          401,
          'authentication_error',
          'unauthenticated',
          'Malformed API key format.',
          req.requestId
        );
        return;
      }

      const keyPrefix = segments.slice(0, 3).join('_');

      let record: ApiKeyLookupRecord | null;
      try {
        record = await this.lookupPrefix(keyPrefix, req.requestId, req.traceparent);
      } catch (err) {
        this.options.logger.error('api_key_lookup_failed', {
          request_id: req.requestId,
          trace_id: req.traceId,
          key_prefix: keyPrefix,
          error: err instanceof Error ? err.message : String(err),
        });
        sendError(
          res,
          503,
          'api_error',
          'internal_error',
          'Authentication service temporarily unavailable.',
          req.requestId
        );
        return;
      }

      if (!record || record.revoked_at !== null) {
        sendError(
          res,
          401,
          'authentication_error',
          'unauthenticated',
          'Invalid or revoked API key.',
          req.requestId
        );
        return;
      }

      const computedDigest = crypto.createHash('sha256').update(token, 'utf8').digest();
      const expectedHex = (record.key_hash ?? '').trim().toLowerCase();
      if (!/^[0-9a-f]{64}$/.test(expectedHex)) {
        sendError(
          res,
          401,
          'authentication_error',
          'unauthenticated',
          'Invalid API key hash configuration.',
          req.requestId
        );
        return;
      }

      const expectedDigest = Buffer.from(expectedHex, 'hex');
      if (
        computedDigest.length !== expectedDigest.length ||
        !crypto.timingSafeEqual(computedDigest, expectedDigest)
      ) {
        sendError(
          res,
          401,
          'authentication_error',
          'unauthenticated',
          'Invalid API key.',
          req.requestId
        );
        return;
      }

      const authenticated: AuthenticatedMerchant = {
        apiKeyId: record.api_key_id,
        merchantId: record.merchant_id,
        keyPrefix: record.key_prefix,
        mode: record.mode,
        rateLimitRps: record.rate_limit_rps,
        burstCapacity: record.burst_capacity,
        feeBps: record.fee_bps,
      };
      req.auth = authenticated;
      next();
    };
  }
}
