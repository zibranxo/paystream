import crypto from 'node:crypto';
import type { NextFunction, Request, Response } from 'express';
import type { Logger } from '../telemetry/logger.js';
import type { GatewayMetrics } from '../telemetry/metrics.js';

const TRACEPARENT_REGEX = /^([0-9a-f]{2})-([0-9a-f]{32})-([0-9a-f]{16})-([0-9a-f]{2})$/i;

function resolveTraceparent(incoming: string | undefined): { traceparent: string; traceId: string } {
  const newSpanId = crypto.randomBytes(8).toString('hex');
  if (incoming) {
    const match = TRACEPARENT_REGEX.exec(incoming.trim());
    if (match) {
      const version = match[1].toLowerCase();
      const traceId = match[2].toLowerCase();
      const parentSpanId = match[3].toLowerCase();
      const flags = match[4].toLowerCase();
      if (
        version !== 'ff' &&
        traceId !== '00000000000000000000000000000000' &&
        parentSpanId !== '0000000000000000'
      ) {
        return {
          traceId,
          traceparent: `${version}-${traceId}-${newSpanId}-${flags}`,
        };
      }
    }
  }

  const traceId = crypto.randomBytes(16).toString('hex');
  return {
    traceId,
    traceparent: `00-${traceId}-${newSpanId}-01`,
  };
}

function normalizeRouteLabel(req: Request): string {
  if (req.route?.path) {
    return `${req.baseUrl}${String(req.route.path)}`;
  }
  if (req.path === '/healthz' || req.path === '/readyz' || req.path === '/metrics') {
    return req.path;
  }
  return `${req.baseUrl || ''}${req.path}` || 'unknown';
}

export function createRequestIdAndTraceMiddleware(logger: Logger, metrics: GatewayMetrics) {
  return (req: Request, res: Response, next: NextFunction): void => {
    const startNs = process.hrtime.bigint();

    const incomingReqId = req.header('x-request-id');
    const requestId =
      incomingReqId && incomingReqId.trim().length > 0
        ? incomingReqId.trim()
        : `req_${crypto.randomUUID()}`;

    const { traceparent, traceId } = resolveTraceparent(req.header('traceparent'));

    req.requestId = requestId;
    req.traceparent = traceparent;
    req.traceId = traceId;

    res.setHeader('X-Request-Id', requestId);

    res.on('finish', () => {
      const durationSec = Number(process.hrtime.bigint() - startNs) / 1e9;
      const route = normalizeRouteLabel(req);
      const method = req.method.toUpperCase();
      const statusCode = String(res.statusCode);

      metrics.httpRequestsTotal.inc({ method, route, status_code: statusCode });
      metrics.httpRequestDurationSeconds.observe({ method, route, status_code: statusCode }, durationSec);
      metrics.gatewayHttpDurationSeconds.observe({ route, method, status_code: statusCode }, durationSec);

      const logPayload = {
        request_id: requestId,
        trace_id: traceId,
        merchant_id: req.auth?.merchantId ?? null,
        payment_id: req.paymentIdForLog ?? (typeof req.params?.id === 'string' ? req.params.id : null),
        method,
        path: req.originalUrl.split('?')[0],
        status_code: res.statusCode,
        duration_ms: Math.round(durationSec * 1000 * 100) / 100,
      };

      if (route === '/healthz' || route === '/readyz' || route === '/metrics') {
        logger.debug('http_request', logPayload);
      } else {
        logger.info('http_request', logPayload);
      }
    });

    next();
  };
}
