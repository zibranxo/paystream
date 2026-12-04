import { Counter, Gauge, Histogram, Registry, collectDefaultMetrics } from 'prom-client';

export interface GatewayMetrics {
  registry: Registry;
  httpRequestsTotal: Counter<'method' | 'route' | 'status_code'>;
  httpRequestDurationSeconds: Histogram<'method' | 'route' | 'status_code'>;
  gatewayHttpDurationSeconds: Histogram<'route' | 'method' | 'status_code'>;
  rateLimitedTotal: Counter<'merchant_id' | 'mode'>;
  redisFallbackActive: Gauge;
  rateLimitDecisionsTotal: Counter<'decision'>;
  idempotencyEventsTotal: Counter<'outcome'>;
  statusCacheTotal: Counter<'outcome'>;
}

export function createGatewayMetrics(options: { collectDefaults?: boolean } = {}): GatewayMetrics {
  const registry = new Registry();
  if (options.collectDefaults !== false) {
    collectDefaultMetrics({ register: registry });
  }

  const httpRequestsTotal = new Counter({
    name: 'paystream_http_requests_total',
    help: 'Total HTTP requests handled by PayStream API Gateway',
    labelNames: ['method', 'route', 'status_code'] as const,
    registers: [registry],
  });

  const httpRequestDurationSeconds = new Histogram({
    name: 'paystream_http_request_duration_seconds',
    help: 'HTTP request duration in seconds for PayStream API Gateway',
    labelNames: ['method', 'route', 'status_code'] as const,
    buckets: [0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5],
    registers: [registry],
  });

  const gatewayHttpDurationSeconds = new Histogram({
    name: 'paystream_gateway_http_duration_seconds',
    help: 'Gateway HTTP request duration in seconds',
    labelNames: ['route', 'method', 'status_code'] as const,
    buckets: [0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5],
    registers: [registry],
  });

  const rateLimitedTotal = new Counter({
    name: 'paystream_gateway_rate_limited_total',
    help: 'Total requests rejected with 429 rate_limited by the gateway',
    labelNames: ['merchant_id', 'mode'] as const,
    registers: [registry],
  });

  const redisFallbackActive = new Gauge({
    name: 'paystream_gateway_redis_fallback_active',
    help: '1 when gateway Redis fallback mode is active, 0 otherwise',
    registers: [registry],
  });
  redisFallbackActive.set(0);

  const rateLimitDecisionsTotal = new Counter({
    name: 'paystream_rate_limit_decisions_total',
    help: 'Rate limiter decision counts',
    labelNames: ['decision'] as const,
    registers: [registry],
  });

  const idempotencyEventsTotal = new Counter({
    name: 'paystream_idempotency_events_total',
    help: 'Tier-1 idempotency events in the gateway',
    labelNames: ['outcome'] as const,
    registers: [registry],
  });

  const statusCacheTotal = new Counter({
    name: 'paystream_status_cache_total',
    help: 'Versioned payment status cache outcomes',
    labelNames: ['outcome'] as const,
    registers: [registry],
  });

  return {
    registry,
    httpRequestsTotal,
    httpRequestDurationSeconds,
    gatewayHttpDurationSeconds,
    rateLimitedTotal,
    redisFallbackActive,
    rateLimitDecisionsTotal,
    idempotencyEventsTotal,
    statusCacheTotal,
  };
}
