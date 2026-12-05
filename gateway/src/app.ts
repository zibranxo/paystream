import cors from 'cors';
import express, { type Express, type NextFunction, type Request, type Response } from 'express';
import { PaymentStatusCache } from './cache/paymentCache.js';
import { forwardJsonRequest } from './clients/httpClient.js';
import {
  InMemoryRedisGatewayClient,
  IoRedisGatewayClient,
  type RedisGatewayClient,
} from './clients/redisClient.js';
import { loadConfig, type GatewayConfig } from './config/env.js';
import { ApiKeyAuthService } from './middleware/auth.js';
import { IdempotencyMiddleware } from './middleware/idempotency.js';
import { RateLimitMiddleware } from './middleware/rateLimit.js';
import { createRequestIdAndTraceMiddleware } from './middleware/requestId.js';
import { createV1Router } from './routes/v1.js';
import { createLogger, type Logger } from './telemetry/logger.js';
import { createGatewayMetrics, type GatewayMetrics } from './telemetry/metrics.js';
import { sendError } from './utils/errors.js';

export interface CreateAppOptions {
  config?: Partial<GatewayConfig>;
  redisClient?: RedisGatewayClient;
  logger?: Logger;
  metrics?: GatewayMetrics;
  collectDefaultMetrics?: boolean;
}

export interface GatewayAppContext {
  app: Express;
  config: GatewayConfig;
  redis: RedisGatewayClient;
  logger: Logger;
  metrics: GatewayMetrics;
  authService: ApiKeyAuthService;
  close(): Promise<void>;
}

function parseCorsOrigin(corsOrigin: string): string | string[] | boolean {
  const trimmed = corsOrigin.trim();
  if (trimmed === '*') return '*';
  const parts = trimmed
    .split(',')
    .map((s) => s.trim())
    .filter(Boolean);
  return parts.length <= 1 ? (parts[0] ?? 'http://localhost:5173') : parts;
}

export function createGatewayApp(options: CreateAppOptions = {}): GatewayAppContext {
  const config = loadConfig(options.config);
  const logger = options.logger ?? createLogger();
  const metrics = options.metrics ?? createGatewayMetrics({ collectDefaults: options.collectDefaultMetrics });
  const redis =
    options.redisClient ??
    (config.redisUrl
      ? new IoRedisGatewayClient(config.redisUrl, logger, {
          luaDir: config.luaDir,
        })
      : new InMemoryRedisGatewayClient(logger));

  const authService = new ApiKeyAuthService({
    coreBaseUrl: config.coreBaseUrl,
    authCacheTtlMs: config.authCacheTtlMs,
    coreTimeoutMs: config.coreTimeoutMs,
    logger,
  });
  const rateLimiter = new RateLimitMiddleware(redis, metrics, logger);
  const idempotency = new IdempotencyMiddleware(redis, metrics, logger);
  const paymentCache = new PaymentStatusCache(
    redis,
    metrics,
    logger,
    config.coreBaseUrl,
    config.coreTimeoutMs,
    config.statusCacheTtlSec
  );

  const app = express();
  app.disable('x-powered-by');

  app.use(
    cors({
      origin: parseCorsOrigin(config.corsOrigin),
      credentials: true,
      exposedHeaders: [
        'X-Request-Id',
        'X-RateLimit-Limit',
        'X-RateLimit-Remaining',
        'X-Idempotent-Replay',
        'Retry-After',
        'X-Cache',
      ],
    })
  );

  app.use(createRequestIdAndTraceMiddleware(logger, metrics));

  app.use(express.json({ limit: '1mb' }));

  // Convert malformed JSON body errors to canonical ErrorEnvelope
  app.use((err: unknown, req: Request, res: Response, next: NextFunction) => {
    if (
      err instanceof SyntaxError &&
      'status' in err &&
      (err as { status?: number }).status === 400
    ) {
      sendError(
        res,
        400,
        'invalid_request',
        'validation_failed',
        'Malformed JSON request body.',
        req.requestId
      );
      return;
    }
    next(err);
  });

  app.get('/healthz', (_req: Request, res: Response) => {
    res.status(200).json({ status: 'ok' });
  });

  app.get('/readyz', async (req: Request, res: Response) => {
    const redisState = redis.isAvailable() ? 'up' : 'fallback';
    try {
      const coreResp = await forwardJsonRequest({
        method: 'GET',
        url: `${config.coreBaseUrl}/readyz`,
        headers: {
          'X-Request-Id': req.requestId,
          traceparent: req.traceparent,
        },
        timeoutMs: 1500,
        target: 'core',
      });

      if (coreResp.status === 200) {
        res.status(200).json({ status: 'ready', core: 'up', redis: redisState });
        return;
      }

      res.status(503).json({
        status: 'not_ready',
        core: 'down',
        core_status: coreResp.status,
        redis: redisState,
      });
    } catch {
      res.status(503).json({
        status: 'not_ready',
        core: 'down',
        redis: redisState,
      });
    }
  });

  app.get('/metrics', async (_req: Request, res: Response) => {
    res.setHeader('Content-Type', metrics.registry.contentType);
    res.status(200).send(await metrics.registry.metrics());
  });

  app.use(
    '/v1',
    createV1Router({
      config,
      authService,
      rateLimiter,
      idempotency,
      paymentCache,
      redis,
      metrics,
      logger,
    })
  );

  app.use((req: Request, res: Response) => {
    sendError(
      res,
      404,
      'invalid_request',
      'resource_not_found',
      `Route ${req.method} ${req.path} not found.`,
      req.requestId
    );
  });

  app.use((err: unknown, req: Request, res: Response, _next: NextFunction) => {
    logger.error('unhandled_gateway_error', {
      request_id: req.requestId,
      trace_id: req.traceId,
      error: err instanceof Error ? err.message : String(err),
    });
    if (!res.headersSent) {
      sendError(
        res,
        500,
        'api_error',
        'internal_error',
        'Internal gateway error.',
        req.requestId
      );
    }
  });

  return {
    app,
    config,
    redis,
    logger,
    metrics,
    authService,
    close: async () => {
      await redis.close();
    },
  };
}
