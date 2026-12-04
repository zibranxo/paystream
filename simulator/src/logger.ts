import crypto from 'node:crypto';
import type { NextFunction, Request, Response } from 'express';

export interface TraceContext {
  traceparent: string;
  trace_id: string;
  span_id: string;
}

const TRACEPARENT_REGEX = /^([0-9a-f]{2})-([0-9a-f]{32})-([0-9a-f]{16})-([0-9a-f]{2})$/i;

export function parseOrCreateTraceparent(headerValue?: string | string[]): TraceContext {
  const raw = Array.isArray(headerValue) ? headerValue[0] : headerValue;
  if (typeof raw === 'string') {
    const trimmed = raw.trim();
    const match = TRACEPARENT_REGEX.exec(trimmed);
    if (match && match[2] !== '00000000000000000000000000000000' && match[3] !== '0000000000000000') {
      const version = match[1].toLowerCase();
      const traceId = match[2].toLowerCase();
      const flags = match[4].toLowerCase();
      const newSpanId = crypto.randomBytes(8).toString('hex');
      return {
        traceparent: `${version}-${traceId}-${newSpanId}-${flags}`,
        trace_id: traceId,
        span_id: newSpanId,
      };
    }
  }

  const traceId = crypto.randomBytes(16).toString('hex');
  const spanId = crypto.randomBytes(8).toString('hex');
  return {
    traceparent: `00-${traceId}-${spanId}-01`,
    trace_id: traceId,
    span_id: spanId,
  };
}

export type LogLevel = 'info' | 'warn' | 'error';

export interface LogRecord {
  timestamp: string;
  level: LogLevel;
  service: 'simulator';
  message: string;
  trace_id?: string;
  span_id?: string;
  traceparent?: string;
  acquirer_ref?: string;
  [key: string]: unknown;
}

export type LogSink = (line: string) => void;

export class StructuredLogger {
  private readonly sink: LogSink;
  private readonly silent: boolean;

  constructor(options?: { sink?: LogSink; silent?: boolean }) {
    this.sink = options?.sink ?? ((line: string) => process.stdout.write(`${line}\n`));
    this.silent = options?.silent ?? process.env.SIM_SILENT_LOGS === 'true';
  }

  log(level: LogLevel, message: string, fields: Record<string, unknown> = {}): LogRecord {
    const record: LogRecord = {
      timestamp: new Date().toISOString(),
      level,
      service: 'simulator',
      message,
      ...fields,
    };
    if (!this.silent) {
      this.sink(JSON.stringify(record));
    }
    return record;
  }

  info(message: string, fields?: Record<string, unknown>): LogRecord {
    return this.log('info', message, fields);
  }

  warn(message: string, fields?: Record<string, unknown>): LogRecord {
    return this.log('warn', message, fields);
  }

  error(message: string, fields?: Record<string, unknown>): LogRecord {
    return this.log('error', message, fields);
  }
}

export interface TracedRequest extends Request {
  trace?: TraceContext;
}

export function traceMiddleware(logger: StructuredLogger) {
  return (req: TracedRequest, res: Response, next: NextFunction): void => {
    const trace = parseOrCreateTraceparent(req.header('traceparent'));
    req.trace = trace;
    res.setHeader('traceparent', trace.traceparent);

    const start = Date.now();
    res.on('finish', () => {
      const bodyRef =
        req.body && typeof req.body === 'object' && typeof req.body.acquirer_ref === 'string'
          ? req.body.acquirer_ref
          : undefined;
      const paramRef = typeof req.params?.acquirerRef === 'string' ? req.params.acquirerRef : undefined;

      logger.info('http_request', {
        method: req.method,
        path: req.path,
        status_code: res.statusCode,
        duration_ms: Date.now() - start,
        trace_id: trace.trace_id,
        span_id: trace.span_id,
        traceparent: trace.traceparent,
        acquirer_ref: bodyRef ?? paramRef,
      });
    });

    next();
  };
}
