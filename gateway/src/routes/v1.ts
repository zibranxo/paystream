import { Router, type NextFunction, type Request, type Response } from 'express';
import type { PaymentStatusCache } from '../cache/paymentCache.js';
import { DownstreamUnavailableError, forwardJsonRequest } from '../clients/httpClient.js';
import type { RedisGatewayClient } from '../clients/redisClient.js';
import type { GatewayConfig } from '../config/env.js';
import type { ApiKeyAuthService } from '../middleware/auth.js';
import type { IdempotencyMiddleware } from '../middleware/idempotency.js';
import type { RateLimitMiddleware } from '../middleware/rateLimit.js';
import {
  CapturePaymentBodySchema,
  ChaosConfigBodySchema,
  CreatePaymentBodySchema,
  CreateWebhookEndpointBodySchema,
  ListPaymentsQuerySchema,
  RefundPaymentBodySchema,
  ResolveBreakBodySchema,
  SettlementDateBodySchema,
  UuidParamSchema,
  VoidPaymentBodySchema,
  zodValidationMiddleware,
} from '../middleware/validate.js';
import type { Logger } from '../telemetry/logger.js';
import { sendError } from '../utils/errors.js';

export interface V1RouterDeps {
  config: GatewayConfig;
  authService: ApiKeyAuthService;
  rateLimiter: RateLimitMiddleware;
  idempotency: IdempotencyMiddleware;
  paymentCache: PaymentStatusCache;
  redis?: RedisGatewayClient;
  logger: Logger;
}

function paramString(value: string | string[] | undefined): string {
  if (Array.isArray(value)) return value[0] ?? '';
  return value ?? '';
}

function buildCoreHeaders(req: Request, includeIdempotency = false): Record<string, string> {
  const headers: Record<string, string> = {
    'X-Merchant-Id': req.auth!.merchantId,
    'X-Request-Id': req.requestId,
    traceparent: req.traceparent,
  };
  if (includeIdempotency && req.idempotencyKey && req.requestHash) {
    headers['X-Idempotency-Key'] = req.idempotencyKey;
    headers['X-Request-Hash'] = req.requestHash;
  }
  return headers;
}

function buildQuerySuffix(req: Request): string {
  const idx = req.originalUrl.indexOf('?');
  return idx >= 0 ? req.originalUrl.slice(idx) : '';
}

function asyncHandler(fn: (req: Request, res: Response, next: NextFunction) => Promise<void>) {
  return (req: Request, res: Response, next: NextFunction): void => {
    void fn(req, res, next).catch(next);
  };
}

export function createV1Router(deps: V1RouterDeps): Router {
  const router = Router();
  const { config, authService, rateLimiter, idempotency, paymentCache } = deps;

  // Strict pipeline order: 1. Auth -> 2. Rate limit -> 3. Zod validation -> 4. Idempotency (scoped to 4 POSTs)
  router.use(authService.middleware());
  router.use(rateLimiter.middleware());

  const handleCoreProxy = (
    internalPathBuilder: (req: Request) => string,
    options: {
      isMutatingIdempotent?: boolean;
      updateCacheFromPayment?: boolean;
      invalidatePaymentCacheOn201?: boolean;
    } = {}
  ) =>
    asyncHandler(async (req: Request, res: Response) => {
      const targetUrl = `${config.coreBaseUrl}${internalPathBuilder(req)}${buildQuerySuffix(req)}`;
      const isIdem = Boolean(options.isMutatingIdempotent);

      try {
        const downstream = await forwardJsonRequest({
          method: req.method,
          url: targetUrl,
          headers: buildCoreHeaders(req, isIdem),
          body: req.method.toUpperCase() === 'GET' ? undefined : (req.body ?? {}),
          timeoutMs: config.coreTimeoutMs,
          target: 'core',
        });

        if (downstream.headers['Retry-After']) {
          res.setHeader('Retry-After', downstream.headers['Retry-After']);
        }
        if (isIdem) {
          res.setHeader('X-Idempotent-Replay', downstream.headers['X-Idempotent-Replay'] ?? 'false');
        }

        if (req.idempotencyFinalizer) {
          await req.idempotencyFinalizer(downstream.status, downstream.body, downstream.headers);
        }

        if (
          options.updateCacheFromPayment &&
          downstream.status >= 200 &&
          downstream.status < 300 &&
          downstream.status !== 202 &&
          downstream.body &&
          typeof downstream.body === 'object'
        ) {
          const paymentObj = downstream.body as Record<string, unknown>;
          if (typeof paymentObj.id === 'string') {
            req.paymentIdForLog = paymentObj.id;
            await paymentCache.setIfNewer(req.auth!.merchantId, paymentObj.id, paymentObj, req.requestId);
          }
        }

        if (options.invalidatePaymentCacheOn201 && downstream.status === 201) {
          const paymentId = paramString(req.params.id);
          if (paymentId) {
            req.paymentIdForLog = paymentId;
            await paymentCache.invalidate(req.auth!.merchantId, paymentId, req.requestId);
          }
        }

        if (downstream.body === null) {
          res.status(downstream.status).end();
        } else {
          res.status(downstream.status).json(downstream.body);
        }
      } catch (err) {
        if (req.idempotencyFinalizer) {
          await req.idempotencyFinalizer(503, null);
        }
        if (err instanceof DownstreamUnavailableError) {
          deps.logger.error('core_downstream_unavailable', {
            request_id: req.requestId,
            trace_id: req.traceId,
            merchant_id: req.auth?.merchantId ?? null,
            error: err.message,
          });
          res.setHeader('Retry-After', '5');
          sendError(
            res,
            503,
            'api_error',
            'acquirer_unavailable',
            'Core payment service temporarily unavailable.',
            req.requestId
          );
          return;
        }
        throw err;
      }
    });

  // 1. Mutating Payment POST routes (strictly require Idempotency-Key)
  router.post(
    '/payments',
    zodValidationMiddleware({ body: CreatePaymentBodySchema }),
    idempotency.middleware(),
    handleCoreProxy(() => '/internal/v1/payments', {
      isMutatingIdempotent: true,
      updateCacheFromPayment: true,
    })
  );

  router.post(
    '/payments/:id/capture',
    zodValidationMiddleware({
      params: UuidParamSchema,
      body: CapturePaymentBodySchema,
      allowEmptyBody: true,
    }),
    idempotency.middleware(),
    handleCoreProxy((req) => `/internal/v1/payments/${encodeURIComponent(paramString(req.params.id))}/capture`, {
      isMutatingIdempotent: true,
      updateCacheFromPayment: true,
    })
  );

  router.post(
    '/payments/:id/void',
    zodValidationMiddleware({
      params: UuidParamSchema,
      body: VoidPaymentBodySchema,
      allowEmptyBody: true,
    }),
    idempotency.middleware(),
    handleCoreProxy((req) => `/internal/v1/payments/${encodeURIComponent(paramString(req.params.id))}/void`, {
      isMutatingIdempotent: true,
      updateCacheFromPayment: true,
    })
  );

  router.post(
    '/payments/:id/refunds',
    zodValidationMiddleware({
      params: UuidParamSchema,
      body: RefundPaymentBodySchema,
    }),
    idempotency.middleware(),
    handleCoreProxy((req) => `/internal/v1/payments/${encodeURIComponent(paramString(req.params.id))}/refunds`, {
      isMutatingIdempotent: true,
      invalidatePaymentCacheOn201: true,
    })
  );

  // 2. Payment Read routes (with versioned cache-aside + single-flight on GET /v1/payments/:id)
  router.get(
    '/payments',
    zodValidationMiddleware({ query: ListPaymentsQuerySchema }),
    handleCoreProxy(() => '/internal/v1/payments')
  );

  router.get(
    '/payments/:id',
    zodValidationMiddleware({ params: UuidParamSchema }),
    asyncHandler(async (req: Request, res: Response) => {
      const paymentId = paramString(req.params.id);
      req.paymentIdForLog = paymentId;
      try {
        const result = await paymentCache.getPayment(
          req.auth!.merchantId,
          paymentId,
          req.requestId,
          req.traceparent
        );
        if (result.headers['Retry-After']) {
          res.setHeader('Retry-After', result.headers['Retry-After']);
        }
        res.setHeader('X-Cache', result.cacheHit ? 'HIT' : 'MISS');
        res.status(result.status).json(result.body);
      } catch (err) {
        if (err instanceof DownstreamUnavailableError) {
          res.setHeader('Retry-After', '5');
          sendError(
            res,
            503,
            'api_error',
            'acquirer_unavailable',
            'Core payment service temporarily unavailable.',
            req.requestId
          );
          return;
        }
        throw err;
      }
    })
  );

  router.get(
    '/payments/:id/events',
    zodValidationMiddleware({ params: UuidParamSchema }),
    handleCoreProxy((req) => `/internal/v1/payments/${encodeURIComponent(paramString(req.params.id))}/events`)
  );

  router.get(
    '/payments/:id/ledger',
    zodValidationMiddleware({ params: UuidParamSchema }),
    handleCoreProxy((req) => `/internal/v1/payments/${encodeURIComponent(paramString(req.params.id))}/ledger`)
  );

  // 3. Settlements & Reconciliation routes (non-payment ops, NO Idempotency-Key required)
  router.post(
    '/settlements/run',
    zodValidationMiddleware({ body: SettlementDateBodySchema }),
    handleCoreProxy(() => '/internal/v1/settlements/run')
  );

  router.get('/settlements', handleCoreProxy(() => '/internal/v1/settlements'));

  router.post(
    '/reconciliation/run',
    zodValidationMiddleware({ body: SettlementDateBodySchema }),
    handleCoreProxy(() => '/internal/v1/reconciliation/run')
  );

  router.get('/reconciliation/runs', handleCoreProxy(() => '/internal/v1/reconciliation/runs'));

  router.get(
    '/reconciliation/runs/:id/breaks',
    zodValidationMiddleware({ params: UuidParamSchema }),
    handleCoreProxy((req) => `/internal/v1/reconciliation/runs/${encodeURIComponent(paramString(req.params.id))}/breaks`)
  );

  router.post(
    '/reconciliation/breaks/:id/resolve',
    zodValidationMiddleware({ params: UuidParamSchema, body: ResolveBreakBodySchema }),
    handleCoreProxy((req) => `/internal/v1/reconciliation/breaks/${encodeURIComponent(paramString(req.params.id))}/resolve`)
  );

  // 4. Webhooks routes
  router.get('/webhook-endpoints', handleCoreProxy(() => '/internal/v1/webhook-endpoints'));

  router.post(
    '/webhook-endpoints',
    zodValidationMiddleware({ body: CreateWebhookEndpointBodySchema }),
    handleCoreProxy(() => '/internal/v1/webhook-endpoints')
  );

  router.get('/webhook-deliveries', handleCoreProxy(() => '/internal/v1/webhook-deliveries'));

  router.post(
    '/webhook-deliveries/:id/replay',
    zodValidationMiddleware({ params: UuidParamSchema }),
    handleCoreProxy((req) => `/internal/v1/webhook-deliveries/${encodeURIComponent(paramString(req.params.id))}/replay`)
  );

  // 5. Dashboard BFF Chaos & Simulator Stats proxy (NO Idempotency-Key required)
  const handleSimProxy = (simPathBuilder: (req: Request) => string) =>
    asyncHandler(async (req: Request, res: Response) => {
      const targetUrl = `${config.simulatorBaseUrl}${simPathBuilder(req)}${buildQuerySuffix(req)}`;
      try {
        const downstream = await forwardJsonRequest({
          method: req.method,
          url: targetUrl,
          headers: {
            'X-Request-Id': req.requestId,
            traceparent: req.traceparent,
          },
          body: req.method.toUpperCase() === 'GET' ? undefined : (req.body ?? {}),
          timeoutMs: config.simulatorTimeoutMs,
          target: 'simulator',
        });
        res.status(downstream.status).json(downstream.body);
      } catch (err) {
        if (err instanceof DownstreamUnavailableError) {
          sendError(
            res,
            503,
            'api_error',
            'acquirer_unavailable',
            'Simulator service temporarily unavailable.',
            req.requestId
          );
          return;
        }
        throw err;
      }
    });

  router.post(
    '/dev/chaos',
    zodValidationMiddleware({ body: ChaosConfigBodySchema }),
    handleSimProxy(() => '/sim/chaos')
  );

  router.get('/dev/chaos', handleSimProxy(() => '/sim/chaos'));
  router.get('/dev/stats', handleSimProxy(() => '/sim/stats'));
  router.get('/dev/stats/:ref', handleSimProxy((req) => `/sim/stats/${encodeURIComponent(paramString(req.params.ref))}`));

  if (process.env.NODE_ENV !== 'production' || process.env.ENABLE_DEV_ROUTES === 'true') {
    router.post(
      '/dev/cache/flush',
      asyncHandler(async (_req: Request, res: Response) => {
        if (deps.redis && deps.redis.isAvailable()) {
          await deps.redis.flushAll();
        }
        res.status(200).json({ status: 'flushed' });
      })
    );
  }

  return router;
}
