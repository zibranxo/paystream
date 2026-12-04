export type LogLevel = 'debug' | 'info' | 'warn' | 'error';

const REDACT_KEYS = new Set([
  'authorization',
  'bearer',
  'token',
  'secret',
  'secret_current',
  'secret_previous',
  'key_hash',
  'password',
]);

function redactValue(key: string, val: unknown): unknown {
  if (REDACT_KEYS.has(key.toLowerCase())) {
    return '[REDACTED]';
  }
  if (typeof val === 'string' && /^Bearer\s+/i.test(val)) {
    return 'Bearer [REDACTED]';
  }
  if (typeof val === 'string' && /^sk_(test|live)_/i.test(val)) {
    const parts = val.split('_');
    return parts.length >= 3 ? `${parts.slice(0, 3).join('_')}_[REDACTED]` : '[REDACTED]';
  }
  if (Array.isArray(val)) {
    return val.map((item) => (typeof item === 'object' && item !== null ? sanitizeObject(item as Record<string, unknown>) : item));
  }
  if (typeof val === 'object' && val !== null) {
    return sanitizeObject(val as Record<string, unknown>);
  }
  return val;
}

function sanitizeObject(obj: Record<string, unknown>): Record<string, unknown> {
  const out: Record<string, unknown> = {};
  for (const [k, v] of Object.entries(obj)) {
    if (v !== undefined) {
      out[k] = redactValue(k, v);
    }
  }
  return out;
}

export interface Logger {
  debug(msg: string, fields?: Record<string, unknown>): void;
  info(msg: string, fields?: Record<string, unknown>): void;
  warn(msg: string, fields?: Record<string, unknown>): void;
  error(msg: string, fields?: Record<string, unknown>): void;
}

export function createLogger(options: { silent?: boolean } = {}): Logger {
  const emit = (level: LogLevel, msg: string, fields: Record<string, unknown> = {}) => {
    if (options.silent) return;
    const entry = {
      timestamp: new Date().toISOString(),
      level,
      service: 'paystream-gateway',
      msg,
      ...sanitizeObject(fields),
    };
    const line = JSON.stringify(entry);
    if (level === 'error') {
      process.stderr.write(line + '\n');
    } else {
      process.stdout.write(line + '\n');
    }
  };

  return {
    debug: (msg, fields) => emit('debug', msg, fields),
    info: (msg, fields) => emit('info', msg, fields),
    warn: (msg, fields) => emit('warn', msg, fields),
    error: (msg, fields) => emit('error', msg, fields),
  };
}
